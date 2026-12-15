#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <math.h>

#include "ceflo.h"
#include "methods.h"
#include "str.h"
#include "text.h"

/*
    Les méthodes de str (et `join` des listes). Les mêmes que celles de
    Ceflo_ref (src/str_methods.c) : mêmes règles, mêmes messages d'erreur.

    Aucune n'appelle de code CeFlo, sauf `join` (un objet peut avoir __str__) :
    les autres ne passent jamais par un point sûr du GC.
*/


//                          ===================================== $ARGUMENTS ==============================================


// Une méthode qui prend entre `min` et `max` arguments.
static void check_args_between(VM *vm, const char *name, int argc, int min, int max){
    if(min == max)
        native_check_args(vm,name,argc,min);
    else if(argc < min || argc > max)
        vm_error(vm,"`%s` prend %d ou %d arguments, mais en reçoit %d",name,min,max,argc);
}

// Un morceau de texte : une str, ou un char qui compte comme une str d'un octet.
static void arg_text(VM *vm, const char *name, Value *value, const char **data, int *length){
    if(IS_STRING(*value)){
        *data = AS_STRING(*value)->chars;
        *length = AS_STRING(*value)->length;
    }else if(IS_CHAR(*value)){
        *data = &value->as.character;
        *length = 1;
    }else{
        vm_error(vm,"`%s` attend un argument de type str, pas %s",name,value_type_name(*value));
    }
}

// Un nombre entier. Un nombre trop grand pour un int est ramené à INT_MAX (ou INT_MIN).
static int arg_int(VM *vm, const char *name, Value value){
    native_check_type(vm,name,value,"number");
    double number = AS_NUMBER(value);
    if(number != floor(number))
        vm_error(vm,"`%s` attend un nombre entier",name);
    if(number > INT_MAX)
        return INT_MAX;
    if(number < INT_MIN)
        return INT_MIN;
    return (int)number;
}

static Value from_buffer(VM *vm, const char *name, buffer_t *buffer){
    if(buffer->size > INT_MAX){
        Buffer_Free(buffer);
        vm_error(vm,"`%s` : la chaîne obtenue serait trop longue",name);
    }
    ObjString *result = string_new(vm,buffer->data,(int)buffer->size);
    Buffer_Free(buffer);
    return OBJ_VAL(result);
}

static Value text_value(VM *vm, const char *chars, int length){
    return OBJ_VAL(string_new(vm,chars,length));
}


//                          ===================================== $CASSE ET ESPACES =======================================


// Une chaîne courte est internée, donc partagée : on travaille sur une copie.
static Value change_case(VM *vm, Value self, bool upper){
    ObjString *str = AS_STRING(self);
    buffer_t buffer;
    newBuffer(&buffer);
    Buffer_Append(&buffer,str->chars,(size_t)str->length);
    text_change_case(buffer.data,str->length,upper);
    return from_buffer(vm,upper ? "upper" : "lower",&buffer);
}

// "Été".upper() donne "ÉTÉ"
VM_METHOD(method_str_upper){
    (void)args;
    native_check_args(vm,"upper",argc,0);
    return change_case(vm,self,true);
}

// "ÉTÉ".lower() donne "été"
VM_METHOD(method_str_lower){
    (void)args;
    native_check_args(vm,"lower",argc,0);
    return change_case(vm,self,false);
}

static Value trim(VM *vm, Value self, bool start, bool end){
    int first, last;
    text_trim(AS_STRING(self)->chars,AS_STRING(self)->length,start,end,&first,&last);
    return text_value(vm,AS_STRING(self)->chars + first,last - first);
}

// "  a b  ".trim() donne "a b"
VM_METHOD(method_str_trim){
    (void)args;
    native_check_args(vm,"trim",argc,0);
    return trim(vm,self,true,true);
}

VM_METHOD(method_str_trim_start){
    (void)args;
    native_check_args(vm,"trim_start",argc,0);
    return trim(vm,self,true,false);
}

VM_METHOD(method_str_trim_end){
    (void)args;
    native_check_args(vm,"trim_end",argc,0);
    return trim(vm,self,false,true);
}


//                          ===================================== $RECHERCHE ==============================================


// "a-b-c".replace("-", "+") remplace tout ; "a-b-c".replace("-", "+", 1) seulement le premier.
VM_METHOD(method_str_replace){
    check_args_between(vm,"replace",argc,2,3);

    const char *old, *new;
    int old_size, new_size;
    arg_text(vm,"replace",&args[0],&old,&old_size);
    arg_text(vm,"replace",&args[1],&new,&new_size);
    int limit = argc == 3 ? arg_int(vm,"replace",args[2]) : INT_MAX;
    if(old_size == 0)
        vm_error(vm,"`replace` : le texte à remplacer ne peut pas être vide");
    if(limit < 0)
        vm_error(vm,"`replace` : le nombre de remplacements ne peut pas être négatif");

    buffer_t buffer;
    newBuffer(&buffer);
    text_replace(&buffer,AS_STRING(self)->chars,AS_STRING(self)->length,old,old_size,new,new_size,limit);
    return from_buffer(vm,"replace",&buffer);
}

VM_METHOD(method_str_contains){
    native_check_args(vm,"contains",argc,1);
    const char *needle;
    int size;
    arg_text(vm,"contains",&args[0],&needle,&size);
    return BOOL_VAL(text_find(AS_STRING(self)->chars,AS_STRING(self)->length,needle,size,0) != -1);
}

// La position en octets, comme s[i], ou -1. "abcb".index_of("b", 2) cherche à partir de l'octet 2.
VM_METHOD(method_str_index_of){
    check_args_between(vm,"index_of",argc,1,2);
    const char *needle;
    int size;
    arg_text(vm,"index_of",&args[0],&needle,&size);
    int from = argc == 2 ? arg_int(vm,"index_of",args[1]) : 0;
    if(from > AS_STRING(self)->length)
        return NUMBER_VAL(-1);
    return NUMBER_VAL(text_find(AS_STRING(self)->chars,AS_STRING(self)->length,needle,size,from));
}

VM_METHOD(method_str_last_index_of){
    native_check_args(vm,"last_index_of",argc,1);
    const char *needle;
    int size;
    arg_text(vm,"last_index_of",&args[0],&needle,&size);
    return NUMBER_VAL(text_find_last(AS_STRING(self)->chars,AS_STRING(self)->length,needle,size));
}

// Le nombre d'apparitions, sans qu'elles se chevauchent : "aaaa".count("aa") vaut 2.
VM_METHOD(method_str_count){
    native_check_args(vm,"count",argc,1);
    const char *needle;
    int size;
    arg_text(vm,"count",&args[0],&needle,&size);
    if(size == 0)
        vm_error(vm,"`count` : le texte cherché ne peut pas être vide");
    return NUMBER_VAL(text_count(AS_STRING(self)->chars,AS_STRING(self)->length,needle,size));
}

VM_METHOD(method_str_starts_with){
    native_check_args(vm,"starts_with",argc,1);
    const char *prefix;
    int size;
    arg_text(vm,"starts_with",&args[0],&prefix,&size);
    ObjString *str = AS_STRING(self);
    return BOOL_VAL(size <= str->length && memcmp(str->chars,prefix,(size_t)size) == 0);
}

VM_METHOD(method_str_ends_with){
    native_check_args(vm,"ends_with",argc,1);
    const char *suffix;
    int size;
    arg_text(vm,"ends_with",&args[0],&suffix,&size);
    ObjString *str = AS_STRING(self);
    return BOOL_VAL(size <= str->length && memcmp(str->chars + str->length - size,suffix,(size_t)size) == 0);
}


//                          ===================================== $DECOUPAGE ==============================================


// Les octets de `debut` à `fin` (exclu). Un index négatif compte depuis la fin, et un index
// trop grand est ramené au bord : "abc".slice(1) donne "bc", "abc".slice(-2, 99) aussi.
VM_METHOD(method_str_slice){
    check_args_between(vm,"slice",argc,1,2);
    ObjString *str = AS_STRING(self);
    int start = text_clamp(arg_int(vm,"slice",args[0]),str->length);
    int end = argc == 2 ? text_clamp(arg_int(vm,"slice",args[1]),str->length) : str->length;
    if(end < start)
        end = start;
    return text_value(vm,str->chars + start,end - start);
}

// "ab".repeat(3) donne "ababab", comme "ab" * 3
VM_METHOD(method_str_repeat){
    native_check_args(vm,"repeat",argc,1);
    int count = arg_int(vm,"repeat",args[0]);
    if(count < 0)
        vm_error(vm,"`repeat` : le nombre de répétitions ne peut pas être négatif");

    ObjString *str = AS_STRING(self);
    if((long long)count * str->length > INT_MAX)
        vm_error(vm,"`repeat` : la chaîne obtenue serait trop longue");

    buffer_t buffer;
    newBuffer(&buffer);
    for(int i = 0; i < count; i++)
        Buffer_Append(&buffer,str->chars,(size_t)str->length);
    return from_buffer(vm,"repeat",&buffer);
}

// À l'envers, caractère par caractère : "été".reverse() donne "été", pas des octets cassés.
VM_METHOD(method_str_reverse){
    (void)args;
    native_check_args(vm,"reverse",argc,0);

    ObjString *str = AS_STRING(self);
    buffer_t buffer;
    newBuffer(&buffer);
    Buffer_Append(&buffer,str->chars,(size_t)str->length);
    text_reverse(str->chars,str->length,buffer.data);
    return from_buffer(vm,"reverse",&buffer);
}

// Complète jusqu'à `longueur` caractères avec `remplissage` (une espace par défaut).
static Value pad(VM *vm, const char *name, Value self, int argc, Value *args, bool at_start){
    check_args_between(vm,name,argc,1,2);
    int target = arg_int(vm,name,args[0]);
    const char *fill = " ";
    int fill_size = 1;
    if(argc == 2)
        arg_text(vm,name,&args[1],&fill,&fill_size);
    if(fill_size == 0)
        vm_error(vm,"`%s` : le remplissage ne peut pas être vide",name);

    ObjString *str = AS_STRING(self);
    int missing = target - utf8_count(str->chars,str->length);
    if(missing <= 0)
        return self;
    if((long long)missing * fill_size + str->length > INT_MAX)
        vm_error(vm,"`%s` : la chaîne obtenue serait trop longue",name);

    buffer_t buffer;
    newBuffer(&buffer);
    if(!at_start)
        Buffer_Append(&buffer,str->chars,(size_t)str->length);
    text_fill(&buffer,fill,fill_size,missing);
    if(at_start)
        Buffer_Append(&buffer,str->chars,(size_t)str->length);
    return from_buffer(vm,name,&buffer);
}

// "7".pad_start(3, "0") donne "007"
VM_METHOD(method_str_pad_start){
    return pad(vm,"pad_start",self,argc,args,true);
}

VM_METHOD(method_str_pad_end){
    return pad(vm,"pad_end",self,argc,args,false);
}

VM_METHOD(method_str_is_empty){
    (void)args;
    native_check_args(vm,"is_empty",argc,0);
    return BOOL_VAL(AS_STRING(self)->length == 0);
}


//                          ===================================== $CARACTERES =============================================


// Le nombre de caractères : "été".char_count() vaut 3, alors que "été".length() vaut 5.
VM_METHOD(method_str_char_count){
    (void)args;
    native_check_args(vm,"char_count",argc,0);
    return NUMBER_VAL(utf8_count(AS_STRING(self)->chars,AS_STRING(self)->length));
}

// La liste des caractères, chacun dans une str : "çà".chars() donne [ "ç" , "à" ]
VM_METHOD(method_str_chars){
    (void)args;
    native_check_args(vm,"chars",argc,0);

    ObjString *str = AS_STRING(self);
    ObjList *result = list_new(vm);
    for(int i = 0; i < str->length; ){
        int size = utf8_size(str->chars + i,str->length - i);
        list_append(vm,result,text_value(vm,str->chars + i,size));
        i += size;
    }
    return OBJ_VAL(result);
}

// Le caractère numéro i, dans une str, ou `none` s'il n'existe pas.
VM_METHOD(method_str_char_at){
    native_check_args(vm,"char_at",argc,1);
    int index = arg_int(vm,"char_at",args[0]);
    ObjString *str = AS_STRING(self);
    if(index < 0)
        return NONE_VAL;

    int offset = utf8_offset(str->chars,str->length,index);
    if(offset >= str->length)
        return NONE_VAL;
    return text_value(vm,str->chars + offset,utf8_size(str->chars + offset,str->length - offset));
}

// Comme slice, mais en caractères : "été !".char_slice(0, 3) donne "été".
VM_METHOD(method_str_char_slice){
    check_args_between(vm,"char_slice",argc,1,2);
    ObjString *str = AS_STRING(self);
    int count = utf8_count(str->chars,str->length);
    int start = text_clamp(arg_int(vm,"char_slice",args[0]),count);
    int end = argc == 2 ? text_clamp(arg_int(vm,"char_slice",args[1]),count) : count;
    if(end < start)
        end = start;

    int first = utf8_offset(str->chars,str->length,start);
    int last = first + utf8_offset(str->chars + first,str->length - first,end - start);
    return text_value(vm,str->chars + first,last - first);
}


//                          ===================================== $LIST ===================================================


// ["a", 1, true].join(", ") donne "a, 1, true". Chaque élément s'écrit comme avec println.
// Afficher un objet appelle son __str__, qui passe par des points sûrs du GC.
VM_METHOD(method_list_join){
    if(argc > 1)
        vm_error(vm,"`join` prend 0 ou 1 argument, mais en reçoit %d",argc);

    // Copiés ici : `args` est sur la pile de la VM, qui peut bouger pendant __str__.
    Value separator = argc == 1 ? args[0] : NONE_VAL;
    const char *sep = "";
    int sep_size = 0;
    if(argc == 1)
        arg_text(vm,"join",&separator,&sep,&sep_size);

    vm_protect(vm,&self);
    vm_protect(vm,&separator);

    buffer_t buffer;
    newBuffer(&buffer);
    // Taille relue à chaque tour : __str__ peut modifier la liste.
    for(int i = 0; i < AS_LIST(self)->count; i++){
        if(i > 0)
            Buffer_Append(&buffer,sep,(size_t)sep_size);
        vm_value_to_buffer(vm,&buffer,AS_LIST(self)->items[i]);
    }

    vm_unprotect(vm,2);
    return from_buffer(vm,"join",&buffer);
}

// lines() : les lignes, sans leur fin \n ou \r\n
VM_METHOD(method_str_lines){
    (void)args;
    native_check_args(vm,"lines",argc,0);

    vm_protect(vm,&self);
    Value result = OBJ_VAL(list_new(vm));
    vm_protect(vm,&result);
    int start = 0;
    while(start < AS_STRING(self)->length){
        const char *text = AS_STRING(self)->chars;
        int size = AS_STRING(self)->length;
        const char *newline = memchr(text + start,'\n',(size_t)(size - start));
        int end = newline != NULL ? (int)(newline - text) : size;
        int length = end - start;
        if(length > 0 && text[end - 1] == '\r')
            length -= 1;
        list_append(vm,AS_LIST(result),text_value(vm,text + start,length));
        start = end + 1;
    }
    vm_unprotect(vm,2);
    return result;
}
