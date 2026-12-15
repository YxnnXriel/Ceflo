/**
 * @file json.c
 * @brief le module `json` : du texte JSON vers les valeurs CeFlo, et retour.
 *        Le même que src/json.c, pour la VM.
 *
 *      import json
 *      var t = json.parse("{\"a\": [1, 2]}")
 *      println(json.stringify(t))              {"a":[1,2]}
 *      println(json.stringify(t, "  "))        avec des retours à la ligne
 *
 *      objet -> map, tableau -> list, null -> none
 *
 * [NOTE]
 *      Le GC ne tourne jamais pendant une native : les listes et maps en
 *      construction n'ont rien à protéger. Seuls les tampons C sont confiés à
 *      vm_hold, pour être rendus si une erreur traverse la lecture.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "ceflo.h"
#include "str.h"
#include "common.h"
#include "natives.h"


static void json_release_buffer(VM *vm, void *pointer){
    (void)vm;
    Buffer_Free(pointer);
}


//                          ===================================== $LECTURE ==============================================


typedef struct{
    VM *vm;
    const char *text;
    int length;
    int index;
    int depth;
}json_reader;

static _Noreturn void json_fail(json_reader *reader, const char *message){
    vm_error(reader->vm,"json invalide : %s (position %d)",message,reader->index);
}

static void json_skip_spaces(json_reader *reader){
    while(reader->index < reader->length){
        char carac = reader->text[reader->index];
        if(carac != ' ' && carac != '\t' && carac != '\n' && carac != '\r')
            return;
        reader->index += 1;
    }
}

static char json_peek(json_reader *reader){
    return reader->index < reader->length ? reader->text[reader->index] : '\0';
}

static bool json_match_word(json_reader *reader, const char *word){
    int size = (int)strlen(word);
    if(reader->index + size > reader->length || memcmp(reader->text + reader->index,word,(size_t)size) != 0)
        return false;
    reader->index += size;
    return true;
}

// -1 si les 4 caractères ne sont pas hexadécimaux.
static int json_hex(json_reader *reader){
    if(reader->index + 4 > reader->length)
        return -1;
    int code = 0;
    for(int i = 0; i < 4; i++){
        char carac = reader->text[reader->index++];
        code *= 16;
        if(carac >= '0' && carac <= '9') code += carac - '0';
        else if(carac >= 'a' && carac <= 'f') code += carac - 'a' + 10;
        else if(carac >= 'A' && carac <= 'F') code += carac - 'A' + 10;
        else return -1;
    }
    return code;
}

static void json_utf8(buffer_t *buffer, unsigned code){
    if(code < 0x80){
        Buffer_Append_Char(buffer,(char)code);
    }else if(code < 0x800){
        Buffer_Append_Char(buffer,(char)(0xC0 | (code >> 6)));
        Buffer_Append_Char(buffer,(char)(0x80 | (code & 0x3F)));
    }else if(code < 0x10000){
        Buffer_Append_Char(buffer,(char)(0xE0 | (code >> 12)));
        Buffer_Append_Char(buffer,(char)(0x80 | ((code >> 6) & 0x3F)));
        Buffer_Append_Char(buffer,(char)(0x80 | (code & 0x3F)));
    }else{
        Buffer_Append_Char(buffer,(char)(0xF0 | (code >> 18)));
        Buffer_Append_Char(buffer,(char)(0x80 | ((code >> 12) & 0x3F)));
        Buffer_Append_Char(buffer,(char)(0x80 | ((code >> 6) & 0x3F)));
        Buffer_Append_Char(buffer,(char)(0x80 | (code & 0x3F)));
    }
}

// Le texte est rangé dans `buffer`. Retourne le problème, ou NULL si la chaîne est bien écrite.
static const char *json_read_string(json_reader *reader, buffer_t *buffer){
    reader->index += 1;
    while(true){
        if(reader->index >= reader->length)
            return "chaîne jamais fermée";

        char carac = reader->text[reader->index++];
        if(carac == '"')
            return NULL;
        if((unsigned char)carac < 0x20)
            return "caractère de contrôle dans une chaîne";
        if(carac != '\\'){
            Buffer_Append_Char(buffer,carac);
            continue;
        }

        if(reader->index >= reader->length)
            return "chaîne jamais fermée";
        char escape = reader->text[reader->index++];
        switch(escape){
            case '"': Buffer_Append_Char(buffer,'"'); break;
            case '\\': Buffer_Append_Char(buffer,'\\'); break;
            case '/': Buffer_Append_Char(buffer,'/'); break;
            case 'b': Buffer_Append_Char(buffer,'\b'); break;
            case 'f': Buffer_Append_Char(buffer,'\f'); break;
            case 'n': Buffer_Append_Char(buffer,'\n'); break;
            case 'r': Buffer_Append_Char(buffer,'\r'); break;
            case 't': Buffer_Append_Char(buffer,'\t'); break;
            case 'u':{
                int code = json_hex(reader);
                if(code < 0)
                    return "\\u attend 4 chiffres hexadécimaux";
                // Une paire de substitution UTF-16 : deux \u pour un seul caractère.
                if(code >= 0xD800 && code <= 0xDBFF && json_match_word(reader,"\\u")){
                    int low = json_hex(reader);
                    if(low < 0)
                        return "\\u attend 4 chiffres hexadécimaux";
                    if(low >= 0xDC00 && low <= 0xDFFF)
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
                json_utf8(buffer,(unsigned)code);
                break;
            }
            default:
                return "séquence d'échappement inconnue";
        }
    }
}

static Value json_read_value(json_reader *reader);

static Value json_read_text(json_reader *reader){
    buffer_t buffer;
    newBuffer(&buffer);
    const char *problem = json_read_string(reader,&buffer);
    if(problem != NULL){
        Buffer_Free(&buffer);
        json_fail(reader,problem);
    }
    ObjString *text = string_copy(reader->vm,buffer.data != NULL ? buffer.data : "",(int)buffer.size);
    Buffer_Free(&buffer);
    return OBJ_VAL(text);
}

static Value json_read_number(json_reader *reader){
    const char *start = reader->text + reader->index;
    int index = reader->index;

    if(json_peek(reader) == '-')
        index += 1;
    if(index >= reader->length || reader->text[index] < '0' || reader->text[index] > '9')
        json_fail(reader,"valeur attendue");

    char *end = NULL;
    double number = strtod(start,&end);
    reader->index += (int)(end - start);
    return NUMBER_VAL(number);
}

static Value json_read_list(json_reader *reader){
    ObjList *list = list_new(reader->vm);
    reader->index += 1;
    json_skip_spaces(reader);
    if(json_peek(reader) == ']'){
        reader->index += 1;
        return OBJ_VAL(list);
    }

    while(true){
        list_append(reader->vm,list,json_read_value(reader));
        json_skip_spaces(reader);
        char carac = json_peek(reader);
        reader->index += 1;
        if(carac == ']')
            return OBJ_VAL(list);
        if(carac != ',')
            json_fail(reader,"`,` ou `]` attendu");
    }
}

static Value json_read_map(json_reader *reader){
    ObjMap *map = map_new(reader->vm);
    reader->index += 1;
    json_skip_spaces(reader);
    if(json_peek(reader) == '}'){
        reader->index += 1;
        return OBJ_VAL(map);
    }

    while(true){
        json_skip_spaces(reader);
        if(json_peek(reader) != '"')
            json_fail(reader,"une clé entre guillemets est attendue");
        Value key = json_read_text(reader);
        json_skip_spaces(reader);
        if(json_peek(reader) != ':')
            json_fail(reader,"`:` attendu");
        reader->index += 1;
        map_set(reader->vm,map,key,json_read_value(reader));

        json_skip_spaces(reader);
        char carac = json_peek(reader);
        reader->index += 1;
        if(carac == '}')
            return OBJ_VAL(map);
        if(carac != ',')
            json_fail(reader,"`,` ou `}` attendu");
    }
}

static Value json_read_value(json_reader *reader){
    json_skip_spaces(reader);
    if(reader->index >= reader->length)
        json_fail(reader,"fin du texte inattendue");
    if(reader->depth > 10000 || ceflo_stack_exceeded())
        json_fail(reader,"trop profondément imbriqué");

    char carac = json_peek(reader);
    Value value;
    reader->depth += 1;

    if(carac == '{')
        value = json_read_map(reader);
    else if(carac == '[')
        value = json_read_list(reader);
    else if(carac == '"')
        value = json_read_text(reader);
    else if(json_match_word(reader,"true"))
        value = BOOL_VAL(true);
    else if(json_match_word(reader,"false"))
        value = BOOL_VAL(false);
    else if(json_match_word(reader,"null"))
        value = NONE_VAL;
    else
        value = json_read_number(reader);

    reader->depth -= 1;
    return value;
}

Value json_parse_text(VM *vm, const char *text, int length){
    json_reader reader = {.vm = vm, .text = text, .length = length};
    Value value = json_read_value(&reader);
    json_skip_spaces(&reader);
    if(reader.index < reader.length)
        json_fail(&reader,"texte en trop après la valeur");
    return value;
}


//                          ===================================== $ECRITURE ==============================================


typedef struct{
    VM *vm;
    buffer_t *buffer;
    const char *indent;
    // Les listes, maps et objets en cours d'écriture : une valeur qui se contient est une erreur.
    Obj **open;
    int open_count;
    int open_capacity;
}json_writer;

static void json_write_text(buffer_t *buffer, const char *text, int length){
    static const char hex[] = "0123456789abcdef";
    Buffer_Append_Char(buffer,'"');
    for(int i = 0; i < length; i++){
        unsigned char carac = (unsigned char)text[i];
        switch(carac){
            case '"': Buffer_Append_Str(buffer,"\\\""); break;
            case '\\': Buffer_Append_Str(buffer,"\\\\"); break;
            case '\n': Buffer_Append_Str(buffer,"\\n"); break;
            case '\r': Buffer_Append_Str(buffer,"\\r"); break;
            case '\t': Buffer_Append_Str(buffer,"\\t"); break;
            case '\b': Buffer_Append_Str(buffer,"\\b"); break;
            case '\f': Buffer_Append_Str(buffer,"\\f"); break;
            default:
                if(carac < 0x20){
                    Buffer_Append_Str(buffer,"\\u00");
                    Buffer_Append_Char(buffer,hex[carac >> 4]);
                    Buffer_Append_Char(buffer,hex[carac & 15]);
                }else{
                    Buffer_Append_Char(buffer,(char)carac);
                }
        }
    }
    Buffer_Append_Char(buffer,'"');
}

static void json_newline(json_writer *writer, int depth){
    if(writer->indent == NULL)
        return;
    Buffer_Append_Char(writer->buffer,'\n');
    for(int i = 0; i < depth; i++)
        Buffer_Append_Str(writer->buffer,writer->indent);
}

static void json_write_value(json_writer *writer, Value value, int depth);

static void json_open(json_writer *writer, Obj *object){
    for(int i = 0; i < writer->open_count; i++){
        if(writer->open[i] == object)
            vm_error(writer->vm,"`stringify` : la valeur se contient elle-même");
    }
    if(ceflo_stack_exceeded())
        vm_error(writer->vm,"`stringify` : valeur trop profonde");
    if(writer->open_count == writer->open_capacity){
        writer->open_capacity = writer->open_capacity == 0 ? 16 : writer->open_capacity * 2;
        writer->open = ceflo_realloc(writer->open,sizeof(Obj*) * (size_t)writer->open_capacity);
    }
    writer->open[writer->open_count++] = object;
}

static void json_close(json_writer *writer){
    writer->open_count -= 1;
}

// Une clé JSON est toujours un texte : 1 devient "1", Couleur.ROUGE devient "ROUGE".
static void json_write_key(json_writer *writer, Value key){
    if(IS_STRING(key)){
        json_write_text(writer->buffer,AS_CSTRING(key),AS_STRING(key)->length);
        return;
    }
    if(IS_ENUM_VALUE(key)){
        ObjString *name = AS_ENUM_VALUE(key)->name;
        json_write_text(writer->buffer,name->chars,name->length);
        return;
    }
    buffer_t text;
    newBuffer(&text);
    vm_value_to_buffer(writer->vm,&text,key);
    json_write_text(writer->buffer,text.data != NULL ? text.data : "",(int)text.size);
    Buffer_Free(&text);
}

static void json_write_entry(json_writer *writer, bool *first, int depth){
    if(!*first)
        Buffer_Append_Char(writer->buffer,',');
    *first = false;
    json_newline(writer,depth + 1);
}

static void json_write_colon(json_writer *writer){
    Buffer_Append_Str(writer->buffer,writer->indent != NULL ? ": " : ":");
}

static void json_write_map(json_writer *writer, ObjMap *map, int depth){
    bool first = true;
    json_open(writer,(Obj*)map);
    Buffer_Append_Char(writer->buffer,'{');
    for(int i = 0; i < map->size; i++){
        if(IS_UNDEFINED(map->entries[i].key))
            continue;
        json_write_entry(writer,&first,depth);
        json_write_key(writer,map->entries[i].key);
        json_write_colon(writer);
        json_write_value(writer,map->entries[i].value,depth + 1);
    }
    if(!first)
        json_newline(writer,depth);
    Buffer_Append_Char(writer->buffer,'}');
    json_close(writer);
}

static void json_write_list(json_writer *writer, ObjList *list, int depth){
    bool first = true;
    json_open(writer,(Obj*)list);
    Buffer_Append_Char(writer->buffer,'[');
    for(int i = 0; i < list->count; i++){
        json_write_entry(writer,&first,depth);
        json_write_value(writer,list->items[i],depth + 1);
    }
    if(!first)
        json_newline(writer,depth);
    Buffer_Append_Char(writer->buffer,']');
    json_close(writer);
}

// Un objet s'écrit avec ses attributs, dans l'ordre de la structure. Les constantes n'en font pas partie.
static void json_write_object(json_writer *writer, ObjInstance *instance, int depth){
    ObjStruct *structure = instance->structure;
    bool first = true;
    json_open(writer,(Obj*)instance);
    Buffer_Append_Char(writer->buffer,'{');
    for(int i = 0; i < structure->field_count; i++){
        if(structure->field_is_const[i] || IS_UNDEFINED(instance->fields[i]))
            continue;
        json_write_entry(writer,&first,depth);
        json_write_text(writer->buffer,structure->field_names[i]->chars,structure->field_names[i]->length);
        json_write_colon(writer);
        json_write_value(writer,instance->fields[i],depth + 1);
    }
    if(!first)
        json_newline(writer,depth);
    Buffer_Append_Char(writer->buffer,'}');
    json_close(writer);
}

static void json_write_value(json_writer *writer, Value value, int depth){
    buffer_t *buffer = writer->buffer;

    switch(value.type){
        case VAL_NONE:
        case VAL_UNDEFINED:
            Buffer_Append_Str(buffer,"null");
            return;
        case VAL_BOOL:
            Buffer_Append_Str(buffer,AS_BOOL(value) ? "true" : "false");
            return;
        case VAL_NUMBER:
            if(!isfinite(AS_NUMBER(value)))
                Buffer_Append_Str(buffer,"null");
            else
                vm_value_to_buffer(writer->vm,buffer,value);
            return;
        case VAL_CHAR:
            json_write_text(buffer,&AS_CHAR(value),1);
            return;
        case VAL_OBJ:
            break;
    }

    switch(OBJ_TYPE(value)){
        case OBJ_STRING:
            json_write_text(buffer,AS_CSTRING(value),AS_STRING(value)->length);
            return;
        case OBJ_LIST:
            json_write_list(writer,AS_LIST(value),depth);
            return;
        case OBJ_MAP:
            json_write_map(writer,AS_MAP(value),depth);
            return;
        case OBJ_INSTANCE:
            json_write_object(writer,AS_INSTANCE(value),depth);
            return;
        case OBJ_ENUM_VALUE:
            json_write_value(writer,AS_ENUM_VALUE(value)->value,depth);
            return;
        default:
            vm_error(writer->vm,"`stringify` : %s ne s'écrit pas en JSON",value_type_name(value));
    }
}

static void json_release_open(VM *vm, void *pointer){
    (void)vm;
    free(*(Obj***)pointer);
}

void json_write(VM *vm, buffer_t *buffer, Value value, const char *indent){
    json_writer writer = {.vm = vm, .buffer = buffer, .indent = indent};
    vm_hold(vm,json_release_open,&writer.open);
    json_write_value(&writer,value,0);
    vm_drop(vm);
    free(writer.open);
}


//                          ===================================== $MODULE ==============================================


// parse(texte) : la valeur, ou une erreur si le texte n'est pas du JSON
static Value json_parse(VM *vm, int argc, Value *args){
    native_check_args(vm,"parse",argc,1);
    native_check_type(vm,"parse",args[0],"str");
    return json_parse_text(vm,AS_CSTRING(args[0]),AS_STRING(args[0])->length);
}

// stringify(valeur) ou stringify(valeur, "  ") : le texte JSON, sur une ligne ou indenté
static Value json_stringify(VM *vm, int argc, Value *args){
    if(argc != 1 && argc != 2)
        vm_error(vm,"`stringify` prend 1 ou 2 arguments, mais en reçoit %d",argc);

    const char *indent = NULL;
    char spaces[11] = {0};
    if(argc == 2){
        if(IS_NUMBER(args[1])){
            double count = AS_NUMBER(args[1]);
            count = count < 0 || count != count ? 0 : (count > 10 ? 10 : count);
            memset(spaces,' ',(size_t)count);
            indent = spaces;
        }else if(IS_STRING(args[1])){
            indent = AS_CSTRING(args[1]);
        }else if(!IS_NONE(args[1])){
            vm_error(vm,"`stringify` : l'indentation est un nombre ou un texte, pas %s",value_type_name(args[1]));
        }
    }

    buffer_t buffer;
    newBuffer(&buffer);
    vm_hold(vm,json_release_buffer,&buffer);
    json_write(vm,&buffer,args[0],indent);
    vm_drop(vm);
    ObjString *result = string_copy(vm,buffer.data != NULL ? buffer.data : "",(int)buffer.size);
    Buffer_Free(&buffer);
    return OBJ_VAL(result);
}

const native_function Json_List[] = {
    {"parse",&json_parse},
    {"stringify",&json_stringify},
    {NULL,NULL}
};
