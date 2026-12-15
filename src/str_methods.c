#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <limits.h>

#include "include/str_methods.h"
#include "include/visitor.h"
#include "include/error.h"
#include "include/text.h"

//                          ===================================== $ARGUMENTS ==============================================


// Une méthode qui prend entre `min` et `max` arguments.
static void check_args_between(ast_t *node, const char *name, int argc, int min, int max){
    if(min == max)
        Value_check_args(node,name,argc,min);
    else if(argc < min || argc > max)
        visitor_error(node,"`%s` prend %d ou %d arguments, mais en reçoit %d",name,min,max,argc);
}

// Un morceau de texte : une str, ou un char qui compte comme une str d'un octet.
static void arg_text(ast_t *node, const char *name, value_t *value, const char **data, int *lenght){
    if(value->type == STRING){
        *data = AS_STRING(value)->str;
        *lenght = AS_STRING(value)->lenght;
    }else if(value->type == CHAR){
        *data = &AS_CHAR(value);
        *lenght = 1;
    }else{
        visitor_error(node,"`%s` attend un argument de type str, pas %s",name,Value_type_name(value));
    }
}

// Un nombre entier. Un nombre trop grand pour un int est ramené à INT_MAX (ou INT_MIN).
static int arg_int(ast_t *node, const char *name, value_t *value){
    Value_check_type(node,name,value,NUMBER);
    double number = AS_NUMBER(value);
    if(number != floor(number))
        visitor_error(node,"`%s` attend un nombre entier",name);
    if(number > INT_MAX)
        return INT_MAX;
    if(number < INT_MIN)
        return INT_MIN;
    return (int)number;
}

static value_t *make_from_buffer(ast_t *node, const char *name, buffer_t *buffer){
    if(buffer->size > INT_MAX){
        Buffer_Free(buffer);
        visitor_error(node,"`%s` : la chaîne obtenue serait trop longue",name);
    }
    value_t *result = makeStringLenght(buffer->data,(int)buffer->size);
    Buffer_Free(buffer);
    return result;
}

//                          ===================================== $CASSE ET ESPACES =======================================


// La nouvelle chaîne n'est encore vue par personne : on peut la changer sur place.
static value_t *change_case(value_t *self, bool upper){
    string_t *str = AS_STRING(self);
    value_t *result = makeStringLenght(str->str,str->lenght);
    text_change_case(AS_STRING(result)->str,str->lenght,upper);
    return result;
}

// "Été".upper() donne "ÉTÉ"
STR_METHOD(Str_upper){
    (void)visitor;(void)args;
    Value_check_args(node,"upper",argc,0);
    return change_case(self,true);
}

// "ÉTÉ".lower() donne "été"
STR_METHOD(Str_lower){
    (void)visitor;(void)args;
    Value_check_args(node,"lower",argc,0);
    return change_case(self,false);
}

static value_t *trim(value_t *self, bool start, bool end){
    int first, last;
    text_trim(AS_STRING(self)->str,AS_STRING(self)->lenght,start,end,&first,&last);
    return makeStringLenght(AS_STRING(self)->str + first,last - first);
}

// "  a b  ".trim() donne "a b"
STR_METHOD(Str_trim){
    (void)visitor;(void)args;
    Value_check_args(node,"trim",argc,0);
    return trim(self,true,true);
}

STR_METHOD(Str_trim_start){
    (void)visitor;(void)args;
    Value_check_args(node,"trim_start",argc,0);
    return trim(self,true,false);
}

STR_METHOD(Str_trim_end){
    (void)visitor;(void)args;
    Value_check_args(node,"trim_end",argc,0);
    return trim(self,false,true);
}


//                          ===================================== $RECHERCHE ==============================================


// "a-b-c".replace("-", "+") remplace tout ; "a-b-c".replace("-", "+", 1) seulement le premier.
STR_METHOD(Str_replace){
    (void)visitor;
    check_args_between(node,"replace",argc,2,3);

    const char *old, *new;
    int old_size, new_size;
    arg_text(node,"replace",args[0],&old,&old_size);
    arg_text(node,"replace",args[1],&new,&new_size);
    int limit = argc == 3 ? arg_int(node,"replace",args[2]) : INT_MAX;
    if(old_size == 0)
        visitor_error(node,"`replace` : le texte à remplacer ne peut pas être vide");
    if(limit < 0)
        visitor_error(node,"`replace` : le nombre de remplacements ne peut pas être négatif");

    buffer_t buffer;
    newBuffer(&buffer);
    text_replace(&buffer,AS_STRING(self)->str,AS_STRING(self)->lenght,old,old_size,new,new_size,limit);
    return make_from_buffer(node,"replace",&buffer);
}

STR_METHOD(Str_contains){
    (void)visitor;
    Value_check_args(node,"contains",argc,1);
    const char *needle;
    int size;
    arg_text(node,"contains",args[0],&needle,&size);
    return makeBool(text_find(AS_STRING(self)->str,AS_STRING(self)->lenght,needle,size,0) != -1);
}

// La position en octets, comme s[i], ou -1. "abcb".index_of("b", 2) cherche à partir de l'octet 2.
STR_METHOD(Str_index_of){
    (void)visitor;
    check_args_between(node,"index_of",argc,1,2);
    const char *needle;
    int size;
    arg_text(node,"index_of",args[0],&needle,&size);
    int from = argc == 2 ? arg_int(node,"index_of",args[1]) : 0;
    if(from > AS_STRING(self)->lenght)
        return makeNumber(-1);
    return makeNumber(text_find(AS_STRING(self)->str,AS_STRING(self)->lenght,needle,size,from));
}

STR_METHOD(Str_last_index_of){
    (void)visitor;
    Value_check_args(node,"last_index_of",argc,1);
    const char *needle;
    int size;
    arg_text(node,"last_index_of",args[0],&needle,&size);

    return makeNumber(text_find_last(AS_STRING(self)->str,AS_STRING(self)->lenght,needle,size));
}

// Le nombre d'apparitions, sans qu'elles se chevauchent : "aaaa".count("aa") vaut 2.
STR_METHOD(Str_count){
    (void)visitor;
    Value_check_args(node,"count",argc,1);
    const char *needle;
    int size;
    arg_text(node,"count",args[0],&needle,&size);
    if(size == 0)
        visitor_error(node,"`count` : le texte cherché ne peut pas être vide");

    return makeNumber(text_count(AS_STRING(self)->str,AS_STRING(self)->lenght,needle,size));
}

STR_METHOD(Str_starts_with){
    (void)visitor;
    Value_check_args(node,"starts_with",argc,1);
    const char *prefix;
    int size;
    arg_text(node,"starts_with",args[0],&prefix,&size);
    string_t *str = AS_STRING(self);
    return makeBool(size <= str->lenght && memcmp(str->str,prefix,(size_t)size) == 0);
}

STR_METHOD(Str_ends_with){
    (void)visitor;
    Value_check_args(node,"ends_with",argc,1);
    const char *suffix;
    int size;
    arg_text(node,"ends_with",args[0],&suffix,&size);
    string_t *str = AS_STRING(self);
    return makeBool(size <= str->lenght && memcmp(str->str + str->lenght - size,suffix,(size_t)size) == 0);
}


//                          ===================================== $DECOUPAGE ==============================================


// Les octets de `debut` à `fin` (exclu). Un index négatif compte depuis la fin, et un index
// trop grand est ramené au bord : "abc".slice(1) donne "bc", "abc".slice(-2, 99) aussi.
STR_METHOD(Str_slice){
    (void)visitor;
    check_args_between(node,"slice",argc,1,2);
    string_t *str = AS_STRING(self);
    int start = text_clamp(arg_int(node,"slice",args[0]),str->lenght);
    int end = argc == 2 ? text_clamp(arg_int(node,"slice",args[1]),str->lenght) : str->lenght;
    if(end < start)
        end = start;
    return makeStringLenght(str->str + start,end - start);
}

// "ab".repeat(3) donne "ababab", comme "ab" * 3
STR_METHOD(Str_repeat){
    (void)visitor;
    Value_check_args(node,"repeat",argc,1);
    int count = arg_int(node,"repeat",args[0]);
    if(count < 0)
        visitor_error(node,"`repeat` : le nombre de répétitions ne peut pas être négatif");

    string_t *str = AS_STRING(self);
    if((long long)count * str->lenght > INT_MAX)
        visitor_error(node,"`repeat` : la chaîne obtenue serait trop longue");

    buffer_t buffer;
    newBuffer(&buffer);
    for(int i = 0; i < count; i++)
        Buffer_Append(&buffer,str->str,(size_t)str->lenght);
    return make_from_buffer(node,"repeat",&buffer);
}

// À l'envers, caractère par caractère : "été".reverse() donne "été", pas des octets cassés.
STR_METHOD(Str_reverse){
    (void)visitor;(void)args;
    Value_check_args(node,"reverse",argc,0);

    string_t *str = AS_STRING(self);
    value_t *result = makeStringLenght(str->str,str->lenght);
    text_reverse(str->str,str->lenght,AS_STRING(result)->str);
    return result;
}

// Complète jusqu'à `longueur` caractères avec `remplissage` (une espace par défaut).
static value_t *pad(ast_t *node, const char *name, value_t *self, value_t **args, int argc, bool at_start){
    check_args_between(node,name,argc,1,2);
    int target = arg_int(node,name,args[0]);
    const char *fill = " ";
    int fill_size = 1;
    if(argc == 2)
        arg_text(node,name,args[1],&fill,&fill_size);
    if(fill_size == 0)
        visitor_error(node,"`%s` : le remplissage ne peut pas être vide",name);

    string_t *str = AS_STRING(self);
    int missing = target - utf8_count(str->str,str->lenght);
    if(missing <= 0)
        return self;
    if((long long)missing * fill_size + str->lenght > INT_MAX)
        visitor_error(node,"`%s` : la chaîne obtenue serait trop longue",name);

    buffer_t buffer;
    newBuffer(&buffer);
    if(!at_start)
        Buffer_Append(&buffer,str->str,(size_t)str->lenght);

    text_fill(&buffer,fill,fill_size,missing);

    if(at_start)
        Buffer_Append(&buffer,str->str,(size_t)str->lenght);
    return make_from_buffer(node,name,&buffer);
}

// "7".pad_start(3, "0") donne "007"
STR_METHOD(Str_pad_start){
    (void)visitor;
    return pad(node,"pad_start",self,args,argc,true);
}

STR_METHOD(Str_pad_end){
    (void)visitor;
    return pad(node,"pad_end",self,args,argc,false);
}

STR_METHOD(Str_is_empty){
    (void)visitor;(void)args;
    Value_check_args(node,"is_empty",argc,0);
    return makeBool(AS_STRING(self)->lenght == 0);
}


//                          ===================================== $CARACTERES =============================================


// Le nombre de caractères : "été".char_count() vaut 3, alors que "été".length() vaut 5.
STR_METHOD(Str_char_count){
    (void)visitor;(void)args;
    Value_check_args(node,"char_count",argc,0);
    return makeNumber(utf8_count(AS_STRING(self)->str,AS_STRING(self)->lenght));
}

// La liste des caractères, chacun dans une str : "çà".chars() donne [ "ç" , "à" ]
STR_METHOD(Str_chars){
    (void)visitor;(void)args;
    Value_check_args(node,"chars",argc,0);

    value_t *result = makeList();
    for(int i = 0; i < AS_STRING(self)->lenght; ){
        int size = utf8_size(AS_STRING(self)->str + i,AS_STRING(self)->lenght - i);
        Value_list_append(result,makeStringLenght(AS_STRING(self)->str + i,size));
        i += size;
    }
    return result;
}

// Le caractère numéro i, dans une str, ou `none` s'il n'existe pas.
STR_METHOD(Str_char_at){
    (void)visitor;
    Value_check_args(node,"char_at",argc,1);
    int index = arg_int(node,"char_at",args[0]);
    string_t *str = AS_STRING(self);
    if(index < 0)
        return makeNone();

    int offset = utf8_offset(str->str,str->lenght,index);
    if(offset >= str->lenght)
        return makeNone();
    return makeStringLenght(str->str + offset,utf8_size(str->str + offset,str->lenght - offset));
}

// Comme slice, mais en caractères : "été !".char_slice(0, 3) donne "été".
STR_METHOD(Str_char_slice){
    (void)visitor;
    check_args_between(node,"char_slice",argc,1,2);
    string_t *str = AS_STRING(self);
    int count = utf8_count(str->str,str->lenght);
    int start = text_clamp(arg_int(node,"char_slice",args[0]),count);
    int end = argc == 2 ? text_clamp(arg_int(node,"char_slice",args[1]),count) : count;
    if(end < start)
        end = start;

    int first = utf8_offset(str->str,str->lenght,start);
    int last = first + utf8_offset(str->str + first,str->lenght - first,end - start);
    return makeStringLenght(str->str + first,last - first);
}


//                          ===================================== $LIST ===================================================


// ["a", 1, true].join(", ") donne "a, 1, true". Chaque élément s'écrit comme avec println.
STR_METHOD(List_join){
    if(argc > 1)
        visitor_error(node,"`join` prend 0 ou 1 argument, mais en reçoit %d",argc);
    const char *sep = "";
    int sep_size = 0;
    if(argc == 1)
        arg_text(node,"join",args[0],&sep,&sep_size);

    buffer_t buffer;
    newBuffer(&buffer);
    // Index relu à chaque tour : afficher un objet peut appeler du code qui modifie la liste.
    for(int i = 0; i < AS_LIST(self)->Size; i++){
        if(i > 0)
            Buffer_Append(&buffer,sep,(size_t)sep_size);
        Value_to_buffer(visitor,&buffer,AS_LIST(self)->Item[i]);
    }
    return make_from_buffer(node,"join",&buffer);
}
