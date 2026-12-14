/**
 * @file json.c
 * @brief le module `json` : du texte JSON vers les valeurs CeFlo, et retour
 *
 *      import json
 *      var t = json.parse("{\"a\": [1, 2]}")
 *      println(json.stringify(t))              {"a":[1,2]}
 *      println(json.stringify(t, "  "))        avec des retours à la ligne
 *
 *      objet -> map, tableau -> list, null -> none
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "include/modules.h"
#include "include/error.h"


//                          ===================================== $LECTURE ==============================================


typedef struct{
    ast_t *node;
    const char *text;
    int lenght;
    int index;
    int depth;
}json_reader_t;

static _Noreturn void json_fail(json_reader_t *reader, const char *message){
    visitor_error(reader->node,"json invalide : %s (position %d)",message,reader->index);
}

static void json_skip_spaces(json_reader_t *reader){
    while(reader->index < reader->lenght){
        char carac = reader->text[reader->index];
        if(carac != ' ' && carac != '\t' && carac != '\n' && carac != '\r')
            return;
        reader->index += 1;
    }
}

static char json_peek(json_reader_t *reader){
    return reader->index < reader->lenght ? reader->text[reader->index] : '\0';
}

static bool json_match_word(json_reader_t *reader, const char *word){
    int size = (int)strlen(word);
    if(reader->index + size > reader->lenght || memcmp(reader->text + reader->index,word,(size_t)size) != 0)
        return false;
    reader->index += size;
    return true;
}

static int json_hex(json_reader_t *reader){
    if(reader->index + 4 > reader->lenght)
        json_fail(reader,"\\u attend 4 chiffres hexadécimaux");
    int code = 0;
    for(int i = 0; i < 4; i++){
        char carac = reader->text[reader->index++];
        code *= 16;
        if(carac >= '0' && carac <= '9') code += carac - '0';
        else if(carac >= 'a' && carac <= 'f') code += carac - 'a' + 10;
        else if(carac >= 'A' && carac <= 'F') code += carac - 'A' + 10;
        else json_fail(reader,"\\u attend 4 chiffres hexadécimaux");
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

// Le texte est rangé dans `buffer`, que l'appelant libère. Retourne false si la chaîne est mal écrite.
static const char *json_read_string(json_reader_t *reader, buffer_t *buffer){
    reader->index += 1;
    while(true){
        if(reader->index >= reader->lenght)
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

        if(reader->index >= reader->lenght)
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
                unsigned code = (unsigned)json_hex(reader);
                // Une paire de substitution UTF-16 : deux \u pour un seul caractère.
                if(code >= 0xD800 && code <= 0xDBFF && json_match_word(reader,"\\u")){
                    unsigned low = (unsigned)json_hex(reader);
                    if(low >= 0xDC00 && low <= 0xDFFF)
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
                json_utf8(buffer,code);
                break;
            }
            default:
                return "séquence d'échappement inconnue";
        }
    }
}

static value_t *json_read_value(json_reader_t *reader);

static value_t *json_read_text(json_reader_t *reader){
    buffer_t buffer;
    newBuffer(&buffer);
    const char *problem = json_read_string(reader,&buffer);
    if(problem != NULL){
        Buffer_Free(&buffer);
        json_fail(reader,problem);
    }
    value_t *text = makeStringLenght(buffer.data != NULL ? buffer.data : "",(int)buffer.size);
    Buffer_Free(&buffer);
    return text;
}

static value_t *json_read_number(json_reader_t *reader){
    const char *start = reader->text + reader->index;
    int index = reader->index;

    if(json_peek(reader) == '-')
        index += 1;
    if(index >= reader->lenght || reader->text[index] < '0' || reader->text[index] > '9')
        json_fail(reader,"valeur attendue");

    char *end = NULL;
    double number = strtod(start,&end);
    reader->index += (int)(end - start);
    return makeNumber(number);
}

static value_t *json_read_list(json_reader_t *reader){
    value_t *list = makeList();
    reader->index += 1;
    json_skip_spaces(reader);
    if(json_peek(reader) == ']'){
        reader->index += 1;
        return list;
    }

    while(true){
        Value_list_append(list,json_read_value(reader));
        json_skip_spaces(reader);
        char carac = json_peek(reader);
        reader->index += 1;
        if(carac == ']')
            return list;
        if(carac != ',')
            json_fail(reader,"`,` ou `]` attendu");
    }
}

static value_t *json_read_map(json_reader_t *reader){
    value_t *map = makeMap();
    reader->index += 1;
    json_skip_spaces(reader);
    if(json_peek(reader) == '}'){
        reader->index += 1;
        return map;
    }

    while(true){
        json_skip_spaces(reader);
        if(json_peek(reader) != '"')
            json_fail(reader,"une clé entre guillemets est attendue");
        value_t *key = json_read_text(reader);
        json_skip_spaces(reader);
        if(json_peek(reader) != ':')
            json_fail(reader,"`:` attendu");
        reader->index += 1;
        Value_map_set(reader->node,map,key,json_read_value(reader));

        json_skip_spaces(reader);
        char carac = json_peek(reader);
        reader->index += 1;
        if(carac == '}')
            return map;
        if(carac != ',')
            json_fail(reader,"`,` ou `}` attendu");
    }
}

static value_t *json_read_value(json_reader_t *reader){
    json_skip_spaces(reader);
    if(reader->index >= reader->lenght)
        json_fail(reader,"fin du texte inattendue");
    if(reader->depth > 10000 || ceflo_stack_exceeded())
        json_fail(reader,"trop profondément imbriqué");

    char carac = json_peek(reader);
    value_t *value = NULL;
    reader->depth += 1;

    if(carac == '{')
        value = json_read_map(reader);
    else if(carac == '[')
        value = json_read_list(reader);
    else if(carac == '"')
        value = json_read_text(reader);
    else if(json_match_word(reader,"true"))
        value = makeBool(true);
    else if(json_match_word(reader,"false"))
        value = makeBool(false);
    else if(json_match_word(reader,"null"))
        value = makeNone();
    else
        value = json_read_number(reader);

    reader->depth -= 1;
    return value;
}

value_t *json_parse_text(ast_t *node, const char *text, int lenght){
    json_reader_t reader = {.node = node, .text = text, .lenght = lenght};
    value_t *value = json_read_value(&reader);
    json_skip_spaces(&reader);
    if(reader.index < reader.lenght)
        json_fail(&reader,"texte en trop après la valeur");
    return value;
}


//                          ===================================== $ECRITURE ==============================================


typedef struct{
    visitor_t *visitor;
    ast_t *node;
    buffer_t *buffer;
    const char *indent;
    value_t *open;         // les listes et maps en cours d'écriture : une valeur qui se contient est une erreur
}json_writer_t;

static void json_write_text(buffer_t *buffer, const char *text, int lenght){
    static const char hex[] = "0123456789abcdef";
    Buffer_Append_Char(buffer,'"');
    for(int i = 0; i < lenght; i++){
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

static void json_newline(json_writer_t *writer, int depth){
    if(writer->indent == NULL)
        return;
    Buffer_Append_Char(writer->buffer,'\n');
    for(int i = 0; i < depth; i++)
        Buffer_Append_Str(writer->buffer,writer->indent);
}

static void json_write_value(json_writer_t *writer, value_t *value, int depth);

static void json_open(json_writer_t *writer, value_t *value){
    list_t *open = AS_LIST(writer->open);
    for(int i = 0; i < open->Size; i++){
        if(open->Item[i] == value)
            visitor_error(writer->node,"`stringify` : la valeur se contient elle-même");
    }
    if(ceflo_stack_exceeded())
        visitor_error(writer->node,"`stringify` : valeur trop profonde");
    Value_list_append(writer->open,value);
}

static void json_close(json_writer_t *writer){
    AS_LIST(writer->open)->Size -= 1;
}

// Une clé JSON est toujours un texte : 1 devient "1", Couleur.ROUGE devient "ROUGE".
static void json_write_key(json_writer_t *writer, value_t *key){
    if(key->type == STRING){
        json_write_text(writer->buffer,AS_STRING(key)->str,AS_STRING(key)->lenght);
        return;
    }
    if(key->type == ENUM_VALUE){
        const char *name = key->as.enumItem.item->variable_name;
        json_write_text(writer->buffer,name,(int)strlen(name));
        return;
    }
    value_t *text = Value_to_string(writer->visitor,key);
    json_write_text(writer->buffer,AS_STRING(text)->str,AS_STRING(text)->lenght);
}

static void json_write_entry(json_writer_t *writer, bool *first, int depth){
    if(!*first)
        Buffer_Append_Char(writer->buffer,',');
    *first = false;
    json_newline(writer,depth + 1);
}

static void json_write_map(json_writer_t *writer, value_t *value, int depth){
    map_t *map = AS_MAP(value);
    bool first = true;
    json_open(writer,value);
    Buffer_Append_Char(writer->buffer,'{');
    for(int i = 0; i < map->size; i++){
        if(map->entries[i].key == NULL)
            continue;
        json_write_entry(writer,&first,depth);
        json_write_key(writer,map->entries[i].key);
        Buffer_Append_Str(writer->buffer,writer->indent != NULL ? ": " : ":");
        json_write_value(writer,map->entries[i].value,depth + 1);
    }
    if(!first)
        json_newline(writer,depth);
    Buffer_Append_Char(writer->buffer,'}');
    json_close(writer);
}

static void json_write_list(json_writer_t *writer, value_t *value, int depth){
    list_t *list = AS_LIST(value);
    bool first = true;
    json_open(writer,value);
    Buffer_Append_Char(writer->buffer,'[');
    for(int i = 0; i < list->Size; i++){
        json_write_entry(writer,&first,depth);
        json_write_value(writer,list->Item[i],depth + 1);
    }
    if(!first)
        json_newline(writer,depth);
    Buffer_Append_Char(writer->buffer,']');
    json_close(writer);
}

// Un objet s'écrit avec ses attributs, dans l'ordre de la structure.
static void json_write_object(json_writer_t *writer, value_t *value, int depth){
    ast_t *definition = value->as.ObjectValue.structure->as.structValue.definition;
    bool first = true;
    json_open(writer,value);
    Buffer_Append_Char(writer->buffer,'{');
    for(int i = 0; i < definition->struct_definition_item->Size; i++){
        for(ast_t *item = List_Get(definition->struct_definition_item,i); item != NULL; item = item->left){
            if(item->type != AST_VARIABLE_DEFINITION || item->is_const)
                break;
            hash_t *attribute = scope_get(value->as.ObjectValue.self,item->variable_definition_name);
            if(attribute == NULL)
                continue;
            json_write_entry(writer,&first,depth);
            json_write_text(writer->buffer,item->variable_definition_name,(int)strlen(item->variable_definition_name));
            Buffer_Append_Str(writer->buffer,writer->indent != NULL ? ": " : ":");
            json_write_value(writer,attribute->value,depth + 1);
        }
    }
    if(!first)
        json_newline(writer,depth);
    Buffer_Append_Char(writer->buffer,'}');
    json_close(writer);
}

static void json_write_value(json_writer_t *writer, value_t *value, int depth){
    buffer_t *buffer = writer->buffer;

    switch(value->type){
        case NONE:
            Buffer_Append_Str(buffer,"null");
            break;
        case BOOL:
            Buffer_Append_Str(buffer,AS_BOOL(value) ? "true" : "false");
            break;
        case NUMBER:
            if(!isfinite(AS_NUMBER(value)))
                Buffer_Append_Str(buffer,"null");
            else
                Value_to_buffer(writer->visitor,buffer,value);
            break;
        case CHAR:
            json_write_text(buffer,&AS_CHAR(value),1);
            break;
        case STRING:
            json_write_text(buffer,AS_STRING(value)->str,AS_STRING(value)->lenght);
            break;
        case LIST:
            json_write_list(writer,value,depth);
            break;
        case MAP:
            json_write_map(writer,value,depth);
            break;
        case OBJECT:
            json_write_object(writer,value,depth);
            break;
        case ENUM_VALUE:
            json_write_value(writer,Value_enum_item_value(value),depth);
            break;
        default:
            visitor_error(writer->node,"`stringify` : %s ne s'écrit pas en JSON",Value_type_name(value));
    }
}

void json_write(visitor_t *visitor, ast_t *node, buffer_t *buffer, value_t *value, const char *indent){
    json_writer_t writer = {
        .visitor = visitor,
        .node = node,
        .buffer = buffer,
        .indent = indent,
        .open = makeList(),
    };
    json_write_value(&writer,value,0);
}


//                          ===================================== $MODULE ==============================================


// parse(texte) : la valeur, ou une erreur si le texte n'est pas du JSON
static value_t *json_parse(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"parse",argc,1);
    Value_check_type(node,"parse",args[0],STRING);
    return json_parse_text(node,AS_STRING(args[0])->str,AS_STRING(args[0])->lenght);
}

// stringify(valeur) ou stringify(valeur, "  ") : le texte JSON, sur une ligne ou indenté
static value_t *json_stringify(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    if(argc != 1 && argc != 2)
        visitor_error(node,"`stringify` prend 1 ou 2 arguments, mais en reçoit %d",argc);

    const char *indent = NULL;
    char spaces[11] = {0};
    if(argc == 2){
        if(args[1]->type == NUMBER){
            int count = (int)AS_NUMBER(args[1]);
            count = count < 0 ? 0 : (count > 10 ? 10 : count);
            memset(spaces,' ',(size_t)count);
            indent = spaces;
        }else if(args[1]->type == STRING){
            indent = AS_STRING(args[1])->str;
        }else if(args[1]->type != NONE){
            visitor_error(node,"`stringify` : l'indentation est un nombre ou un texte, pas %s",Value_type_name(args[1]));
        }
    }

    buffer_t buffer;
    newBuffer(&buffer);
    error_hold(&buffer,error_release_buffer);
    json_write(visitor,node,&buffer,args[0],indent);
    error_drop(&buffer);
    value_t *result = makeStringLenght(buffer.data != NULL ? buffer.data : "",(int)buffer.size);
    Buffer_Free(&buffer);
    return result;
}

static const module_function_t Json_List[] = {
    {"parse",&json_parse},
    {"stringify",&json_stringify},
    {NULL,NULL}
};

void json_define_all(visitor_t *visitor, scope_t *scope){
    (void)visitor;
    modules_define_functions(scope,Json_List);
}
