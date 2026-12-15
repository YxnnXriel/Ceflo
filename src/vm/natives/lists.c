#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>

#include "ceflo.h"
#include "methods.h"

/*
    Les méthodes de list qui prennent une fonction (map, for_each, reduce, find,
    find_index, some, every, sort) et les autres (index_of, contains, reverse,
    slice, pop, insert, clear, copy), puis celles de map (entries, copy, clear,
    merge). Les mêmes que celles de Ceflo_ref (src/Value.c) : mêmes règles,
    mêmes messages d'erreur.

    Une fonction appelée passe par des points sûrs du GC : tout ce qu'une méthode
    garde pendant l'appel est protégé (vm_protect), et la taille de la liste est
    relue à chaque tour, car la fonction peut la modifier.
*/


//                          ===================================== $OUTILS =================================================


static void check_callable(VM *vm, const char *name, Value value){
    if(!IS_CLOSURE(value) && !IS_NATIVE(value) && !IS_BOUND_METHOD(value))
        vm_error(vm,"`%s` attend une fonction, pas %s",name,value_type_name(value));
}

// f(element) ou f(element, index) : la fonction reçoit l'index si elle prend deux paramètres.
static Value call_with_item(VM *vm, Value function, Value item, int index){
    Value args[2] = {item,NUMBER_VAL(index)};
    int argc = IS_CLOSURE(function) && AS_CLOSURE(function)->function->arity == 2 ? 2 : 1;
    return vm_call(vm,function,argc,args);
}

static int check_index(VM *vm, const char *name, Value index){
    native_check_type(vm,name,index,"number");
    if(AS_NUMBER(index) != floor(AS_NUMBER(index)))
        vm_error(vm,"`%s` attend un index entier",name);
    // Un index aussi grand n'existe jamais : on évite de le convertir en int.
    return fabs(AS_NUMBER(index)) < INT_MAX ? (int)AS_NUMBER(index) : -1;
}

// Un index négatif compte depuis la fin : -1 est le dernier.
static int slice_bound(VM *vm, const char *name, Value value, int size){
    int index = check_index(vm,name,value);
    if(AS_NUMBER(value) < 0)
        index = AS_NUMBER(value) < -size ? 0 : size + (int)AS_NUMBER(value);
    if(AS_NUMBER(value) > size)
        index = size;
    return index < 0 ? 0 : (index > size ? size : index);
}

static int position_of(Value self, Value wanted){
    for(int i = 0; i < AS_LIST(self)->count; i++){
        if(value_equals(AS_LIST(self)->items[i],wanted))
            return i;
    }
    return -1;
}

// La première position où la fonction est vraie, ou -1.
static int find_position(VM *vm, Value self, Value function, const char *name){
    check_callable(vm,name,function);
    Value item = NONE_VAL;
    vm_protect(vm,&self);
    vm_protect(vm,&function);
    vm_protect(vm,&item);

    int found = -1;
    for(int i = 0; i < AS_LIST(self)->count; i++){
        item = AS_LIST(self)->items[i];
        if(value_is_true(call_with_item(vm,function,item,i))){
            found = i;
            break;
        }
    }

    vm_unprotect(vm,3);
    return found;
}


//                          ===================================== $FONCTIONS ==============================================


VM_METHOD(method_list_map){
    native_check_args(vm,"map",argc,1);
    check_callable(vm,"map",args[0]);

    Value function = args[0];
    Value result = OBJ_VAL(list_new(vm));
    Value item = NONE_VAL;
    vm_protect(vm,&self);
    vm_protect(vm,&function);
    vm_protect(vm,&result);
    vm_protect(vm,&item);

    for(int i = 0; i < AS_LIST(self)->count; i++){
        item = AS_LIST(self)->items[i];
        item = call_with_item(vm,function,item,i);
        list_append(vm,AS_LIST(result),item);
    }

    vm_unprotect(vm,4);
    return result;
}

VM_METHOD(method_list_for_each){
    native_check_args(vm,"for_each",argc,1);
    check_callable(vm,"for_each",args[0]);

    Value function = args[0];
    Value item = NONE_VAL;
    vm_protect(vm,&self);
    vm_protect(vm,&function);
    vm_protect(vm,&item);

    for(int i = 0; i < AS_LIST(self)->count; i++){
        item = AS_LIST(self)->items[i];
        call_with_item(vm,function,item,i);
    }

    vm_unprotect(vm,3);
    return NONE_VAL;
}

// reduce(f, depart) : f(accumulateur, element). Sans départ, le premier élément l'est.
VM_METHOD(method_list_reduce){
    if(argc != 1 && argc != 2)
        vm_error(vm,"`reduce` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    check_callable(vm,"reduce",args[0]);

    Value function = args[0];
    Value total = argc == 2 ? args[1] : NONE_VAL;
    int start = 0;
    if(argc == 1){
        if(AS_LIST(self)->count == 0)
            vm_error(vm,"`reduce` d'une liste vide a besoin d'une valeur de départ");
        total = AS_LIST(self)->items[0];
        start = 1;
    }

    vm_protect(vm,&self);
    vm_protect(vm,&function);
    vm_protect(vm,&total);

    for(int i = start; i < AS_LIST(self)->count; i++){
        Value pair[2] = {total,AS_LIST(self)->items[i]};
        total = vm_call(vm,function,2,pair);
    }

    vm_unprotect(vm,3);
    return total;
}

VM_METHOD(method_list_find){
    native_check_args(vm,"find",argc,1);
    int index = find_position(vm,self,args[0],"find");
    return index >= 0 && index < AS_LIST(self)->count ? AS_LIST(self)->items[index] : NONE_VAL;
}

VM_METHOD(method_list_find_index){
    native_check_args(vm,"find_index",argc,1);
    return NUMBER_VAL(find_position(vm,self,args[0],"find_index"));
}

VM_METHOD(method_list_some){
    native_check_args(vm,"some",argc,1);
    return BOOL_VAL(find_position(vm,self,args[0],"some") >= 0);
}

VM_METHOD(method_list_every){
    native_check_args(vm,"every",argc,1);
    check_callable(vm,"every",args[0]);

    Value function = args[0];
    Value item = NONE_VAL;
    vm_protect(vm,&self);
    vm_protect(vm,&function);
    vm_protect(vm,&item);

    bool all = true;
    for(int i = 0; i < AS_LIST(self)->count; i++){
        item = AS_LIST(self)->items[i];
        if(!value_is_true(call_with_item(vm,function,item,i))){
            all = false;
            break;
        }
    }

    vm_unprotect(vm,3);
    return BOOL_VAL(all);
}


//                          ===================================== $TRI ====================================================


/*
    sort() range les nombres et les textes dans l'ordre naturel. sort(f) demande à f(a, b) :
    un nombre négatif si a passe avant b, positif s'il passe après, 0 sinon (ou un bool :
    true si a passe avant b). Le tri est stable : deux éléments égaux gardent leur ordre.
*/

static bool is_numeric(Value value){
    return IS_NUMBER(value) || IS_BOOL(value) || IS_CHAR(value);
}

static double as_double(Value value){
    if(IS_NUMBER(value)) return AS_NUMBER(value);
    if(IS_BOOL(value)) return AS_BOOL(value) ? 1 : 0;
    return (unsigned char)AS_CHAR(value);
}

// Un texte : une str, ou un char qui compte comme une str d'un octet.
static bool text_view(Value *value, const char **data, int *length){
    if(IS_STRING(*value)){
        *data = AS_STRING(*value)->chars;
        *length = AS_STRING(*value)->length;
        return true;
    }
    if(IS_CHAR(*value)){
        *data = &value->as.character;
        *length = 1;
        return true;
    }
    return false;
}

static int sort_compare(VM *vm, Value compare, Value a, Value b){
    if(!IS_NONE(compare)){
        Value pair[2] = {a,b};
        Value order = vm_call(vm,compare,2,pair);
        if(IS_BOOL(order))
            return AS_BOOL(order) ? -1 : 1;
        if(!IS_NUMBER(order))
            vm_error(vm,"`sort` : la fonction doit retourner un nombre, pas %s",value_type_name(order));
        return AS_NUMBER(order) < 0 ? -1 : (AS_NUMBER(order) > 0 ? 1 : 0);
    }

    if(is_numeric(a) && is_numeric(b)){
        double x = as_double(a), y = as_double(b);
        return x < y ? -1 : (x > y ? 1 : 0);
    }

    const char *x, *y;
    int size_x, size_y;
    if(!(IS_STRING(a) || IS_STRING(b)) || !text_view(&a,&x,&size_x) || !text_view(&b,&y,&size_y))
        vm_error(vm,"`sort` ne sait pas comparer %s et %s",value_type_name(a),value_type_name(b));
    int order = memcmp(x,y,(size_t)(size_x < size_y ? size_x : size_y));
    return order != 0 ? order : size_x - size_y;
}

static void merge_sort(VM *vm, Value compare, Value *items, Value *scratch, int size){
    if(size < 2)
        return;
    int half = size / 2;
    merge_sort(vm,compare,items,scratch,half);
    merge_sort(vm,compare,items + half,scratch,size - half);

    int i = 0, j = half, k = 0;
    while(i < half && j < size){
        if(sort_compare(vm,compare,items[j],items[i]) < 0)
            scratch[k++] = items[j++];
        else
            scratch[k++] = items[i++];
    }
    while(i < half) scratch[k++] = items[i++];
    while(j < size) scratch[k++] = items[j++];
    memcpy(items,scratch,(size_t)size * sizeof(Value));
}

static void release_items(VM *vm, void *pointer){
    (void)vm;
    free(pointer);
}

VM_METHOD(method_list_sort){
    if(argc > 1)
        vm_error(vm,"`sort` prend au plus 1 argument, mais en reçoit %d",argc);
    if(argc == 1)
        check_callable(vm,"sort",args[0]);

    int size = AS_LIST(self)->count;
    if(size < 2)
        return self;

    // On trie une copie : la fonction de comparaison peut modifier la liste pendant le tri.
    // Les éléments restent vivants dans `keep`, que le GC voit.
    Value compare = argc == 1 ? args[0] : NONE_VAL;
    Value keep = OBJ_VAL(list_new(vm));
    vm_protect(vm,&self);
    vm_protect(vm,&compare);
    vm_protect(vm,&keep);
    for(int i = 0; i < size; i++)
        list_append(vm,AS_LIST(keep),AS_LIST(self)->items[i]);

    Value *items = malloc((size_t)size * 2 * sizeof(Value));
    if(items == NULL)
        vm_error(vm,"`sort` : plus de mémoire");
    memcpy(items,AS_LIST(keep)->items,(size_t)size * sizeof(Value));

    vm_hold(vm,release_items,items);
    merge_sort(vm,compare,items,items + size,size);
    vm_drop(vm);

    if(AS_LIST(self)->count == size)
        memcpy(AS_LIST(self)->items,items,(size_t)size * sizeof(Value));
    free(items);

    vm_unprotect(vm,3);
    return self;
}


//                          ===================================== $LISTES =================================================


VM_METHOD(method_list_index_of){
    native_check_args(vm,"index_of",argc,1);
    return NUMBER_VAL(position_of(self,args[0]));
}

VM_METHOD(method_list_contains){
    native_check_args(vm,"contains",argc,1);
    return BOOL_VAL(position_of(self,args[0]) >= 0);
}

VM_METHOD(method_list_reverse){
    (void)args;
    native_check_args(vm,"reverse",argc,0);
    ObjList *list = AS_LIST(self);
    for(int i = 0, j = list->count - 1; i < j; i++, j--){
        Value saved = list->items[i];
        list->items[i] = list->items[j];
        list->items[j] = saved;
    }
    return self;
}

VM_METHOD(method_list_slice){
    if(argc < 1 || argc > 2)
        vm_error(vm,"`slice` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    int size = AS_LIST(self)->count;
    int start = slice_bound(vm,"slice",args[0],size);
    int end = argc == 2 ? slice_bound(vm,"slice",args[1],size) : size;
    if(end < start)
        end = start;

    vm_protect(vm,&self);
    ObjList *result = list_new(vm);
    Value kept = OBJ_VAL(result);
    vm_protect(vm,&kept);
    for(int i = start; i < end; i++)
        list_append(vm,result,AS_LIST(self)->items[i]);
    vm_unprotect(vm,2);
    return kept;
}

VM_METHOD(method_list_pop){
    (void)args;
    native_check_args(vm,"pop",argc,0);
    ObjList *list = AS_LIST(self);
    if(list->count == 0)
        return NONE_VAL;
    list->count -= 1;
    return list->items[list->count];
}

// insert(i, valeur) : la valeur prend la place i, la suite se décale
VM_METHOD(method_list_insert){
    native_check_args(vm,"insert",argc,2);
    ObjList *list = AS_LIST(self);
    int index = slice_bound(vm,"insert",args[0],list->count);
    Value value = args[1];
    list_append(vm,list,value);
    memmove(&list->items[index + 1],&list->items[index],(size_t)(list->count - 1 - index) * sizeof(Value));
    list->items[index] = value;
    return NONE_VAL;
}

VM_METHOD(method_list_clear){
    (void)args;
    native_check_args(vm,"clear",argc,0);
    AS_LIST(self)->count = 0;
    return NONE_VAL;
}

VM_METHOD(method_list_copy){
    (void)args;
    native_check_args(vm,"copy",argc,0);
    vm_protect(vm,&self);
    ObjList *result = list_new(vm);
    Value kept = OBJ_VAL(result);
    vm_protect(vm,&kept);
    for(int i = 0; i < AS_LIST(self)->count; i++)
        list_append(vm,result,AS_LIST(self)->items[i]);
    vm_unprotect(vm,2);
    return kept;
}


//                          ===================================== $MAP ====================================================


// entries() : [ [cle, valeur] , ... ]
VM_METHOD(method_map_entries){
    (void)args;
    native_check_args(vm,"entries",argc,0);

    Value result = OBJ_VAL(list_new(vm));
    Value pair = NONE_VAL;
    vm_protect(vm,&self);
    vm_protect(vm,&result);
    vm_protect(vm,&pair);
    for(int i = 0; i < AS_MAP(self)->size; i++){
        if(IS_UNDEFINED(AS_MAP(self)->entries[i].key))
            continue;
        pair = OBJ_VAL(list_new(vm));
        list_append(vm,AS_LIST(pair),AS_MAP(self)->entries[i].key);
        list_append(vm,AS_LIST(pair),AS_MAP(self)->entries[i].value);
        list_append(vm,AS_LIST(result),pair);
    }
    vm_unprotect(vm,3);
    return result;
}

VM_METHOD(method_map_copy){
    (void)args;
    native_check_args(vm,"copy",argc,0);

    Value result = OBJ_VAL(map_new(vm));
    vm_protect(vm,&self);
    vm_protect(vm,&result);
    for(int i = 0; i < AS_MAP(self)->size; i++){
        if(!IS_UNDEFINED(AS_MAP(self)->entries[i].key))
            map_set(vm,AS_MAP(result),AS_MAP(self)->entries[i].key,AS_MAP(self)->entries[i].value);
    }
    vm_unprotect(vm,2);
    return result;
}

VM_METHOD(method_map_clear){
    (void)args;
    native_check_args(vm,"clear",argc,0);
    ObjMap *map = AS_MAP(self);
    for(int i = 0; i < map->size; i++){
        Value key = map->entries[i].key;
        if(!IS_UNDEFINED(key))
            map_remove(map,key);
    }
    return NONE_VAL;
}

// merge(autre) : ajoute ou remplace les clés de l'autre map, et retourne celui-ci
VM_METHOD(method_map_merge){
    native_check_args(vm,"merge",argc,1);
    native_check_type(vm,"merge",args[0],"map");

    Value other = args[0];
    vm_protect(vm,&self);
    vm_protect(vm,&other);
    for(int i = 0; i < AS_MAP(other)->size; i++){
        if(!IS_UNDEFINED(AS_MAP(other)->entries[i].key))
            map_set(vm,AS_MAP(self),AS_MAP(other)->entries[i].key,AS_MAP(other)->entries[i].value);
    }
    vm_unprotect(vm,2);
    return self;
}
