#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "include/error.h"
#include "include/ast.h"
#include "include/visitor.h"

try_frame_t *error_try_current;

typedef struct SOURCE_STRUCT{
    char *name;
    char *code;
    struct SOURCE_STRUCT *next;
}source_t;

static source_t *sources;

const char *error_add_source(const char *name, char *code){
    source_t *source = ceflo_alloc(sizeof(*source));
    allowChar(&source->name,name);
    source->code = code;
    source->next = sources;
    sources = source;
    return source->name;
}

void error_free_sources(void){
    while(sources != NULL){
        source_t *next = sources->next;
        free(sources->name);
        free(sources->code);
        free(sources);
        sources = next;
    }
}

static const char *error_find_line(const char *file, int line){
    for(source_t *source = sources; source != NULL; source = source->next){
        if(source->name != file)
            continue;

        const char *cursor = source->code;
        for(int i = 1; i < line; i++){
            cursor = strchr(cursor,'\n');
            if(cursor == NULL)
                return NULL;
            cursor += 1;
        }
        return cursor;
    }
    return NULL;
}

/**
 * @brief affiche la ligne fautive, et un `^` sous la colonne de l'erreur
 */
static void error_print_location(const char *file, int line, int colone){
    if(file == NULL)
        return;

    fprintf(stderr,"  --> %s:%d:%d\n",file,line,colone);

    const char *text = error_find_line(file,line);
    if(text == NULL)
        return;

    int lenght = (int)strcspn(text,"\r\n");
    fprintf(stderr,"%5d | %.*s\n",line,lenght,text);
    fprintf(stderr,"      | ");
    for(int i = 0; i < colone - 1 && i < lenght; i++){
        // Les octets de suite UTF-8 n'occupent pas de colonne à l'écran.
        if(((unsigned char)text[i] & 0xC0) != 0x80)
            fputc(text[i] == '\t' ? '\t' : ' ',stderr);
    }
    fprintf(stderr,"^\n");
}

static void error_print_header(const char *title, const char *file, int line, int colone, const char *message){
    fflush(stdout);
    fprintf(stderr,"%s: %s\n",title,message);
    error_print_location(file,line,colone);
}

static _Noreturn void error_report(const char *title, const char *file, int line, int colone, const char *format, va_list args){
    fflush(stdout);
    fprintf(stderr,"%s: ",title);
    vfprintf(stderr,format,args);
    fprintf(stderr,"\n");
    error_print_location(file,line,colone);
    exit(1);
}

void error_syntax(const char *file, int line, int colone, const char *format, ...){
    va_list args;
    va_start(args,format);
    error_report("erreur de syntaxe",file,line,colone,format,args);
}


//                          ===================================== $TRY ==============================================


struct ERROR_HOLD{
    void *pointer;
    void (*release)(void *pointer);
    struct ERROR_HOLD *next;
};

void error_try_push(try_frame_t *frame){
    frame->previous = error_try_current;
    frame->error = NULL;
    frame->holds = NULL;
    error_try_current = frame;
}

static void error_free_holds(try_frame_t *frame, bool release){
    while(frame->holds != NULL){
        error_hold_t *hold = frame->holds;
        frame->holds = hold->next;
        if(release)
            hold->release(hold->pointer);
        free(hold);
    }
}

void error_try_pop(try_frame_t *frame){
    error_free_holds(frame,false);
    error_try_current = frame->previous;
}

void error_hold(void *pointer, void (*release)(void *pointer)){
    if(error_try_current == NULL)
        return;
    error_hold_t *hold = ceflo_alloc(sizeof(*hold));
    hold->pointer = pointer;
    hold->release = release;
    hold->next = error_try_current->holds;
    error_try_current->holds = hold;
}

void error_drop(void *pointer){
    if(error_try_current == NULL)
        return;
    for(error_hold_t **link = &error_try_current->holds; *link != NULL; link = &(*link)->next){
        if((*link)->pointer == pointer){
            error_hold_t *hold = *link;
            *link = hold->next;
            free(hold);
            return;
        }
    }
}

void error_release_buffer(void *buffer){
    Buffer_Free(buffer);
}

static _Noreturn void error_jump(value_t *value){
    try_frame_t *frame = error_try_current;
    // On est encore sur la pile de l'erreur : les buffer_t confiés y sont toujours lisibles.
    error_free_holds(frame,true);
    error_try_current = frame->previous;
    frame->error = value;
    Value_printing_reset();
    longjmp(frame->jump,1);
}

// Le nom du fichier tel que l'erreur l'a gardé : on retrouve sa source pour afficher la ligne.
static const char *error_known_file(const char *name){
    for(source_t *source = sources; source != NULL; source = source->next){
        if(strcmp(source->name,name) == 0)
            return source->name;
    }
    return NULL;
}

/**
 * @brief le texte d'une erreur : `message` pour un map d'erreur, sinon la valeur elle-même
 */
static char *error_text(visitor_t *visitor, value_t *value){
    if(value->type == MAP){
        value_t *message = Value_map_get_name(value,"message");
        if(message != NULL)
            value = message;
    }

    buffer_t buffer;
    newBuffer(&buffer);
    if(visitor != NULL)
        Value_to_buffer(visitor,&buffer,value);
    else if(value->type == STRING)
        Buffer_Append(&buffer,AS_STRING(value)->str,(size_t)AS_STRING(value)->lenght);
    else
        Buffer_Append_Str(&buffer,Value_type_name(value));
    return buffer.data;
}

void error_fatal_value(visitor_t *visitor, const ast_t *node, value_t *value, const char *prefix){
    const char *file = node != NULL ? node->file : NULL;
    int line = node != NULL ? node->line : 0;
    int colone = node != NULL ? node->colone : 0;

    // Une erreur relancée garde l'endroit où elle est née.
    if(value->type == MAP){
        value_t *where = Value_map_get_name(value,"fichier");
        value_t *at_line = Value_map_get_name(value,"ligne");
        value_t *at_colone = Value_map_get_name(value,"colonne");
        if(where != NULL && where->type == STRING && at_line != NULL && at_line->type == NUMBER){
            const char *known = error_known_file(AS_STRING(where)->str);
            file = known != NULL ? known : AS_STRING(where)->str;
            line = (int)AS_NUMBER(at_line);
            colone = at_colone != NULL && at_colone->type == NUMBER ? (int)AS_NUMBER(at_colone) : 1;
        }
    }

    char *text = error_text(visitor,value);
    buffer_t message;
    newBuffer(&message);
    if(prefix != NULL)
        Buffer_Append_Str(&message,prefix);
    Buffer_Append_Str(&message,text);
    free(text);

    // file peut venir d'une chaîne du programme : on l'affiche avant de tout libérer.
    error_print_header("erreur",file,line,colone,message.data);
    Buffer_Free(&message);
    exit(1);
}

void error_throw(visitor_t *visitor, const ast_t *node, value_t *value){
    if(error_try_current != NULL)
        error_jump(value);
    error_fatal_value(visitor,node,value,NULL);
}

void visitor_error(const ast_t *node, const char *format, ...){
    va_list args;
    va_start(args,format);

    if(error_try_current == NULL){
        error_report(
            "erreur",
            node != NULL ? node->file : NULL,
            node != NULL ? node->line : 0,
            node != NULL ? node->colone : 0,
            format,
            args
        );
    }

    char text[1024];
    vsnprintf(text,sizeof(text),format,args);
    va_end(args);

    value_t *error = makeMap();
    Value_map_set_name(error,"message",makeString(text));
    if(node != NULL && node->file != NULL){
        Value_map_set_name(error,"fichier",makeString(node->file));
        Value_map_set_name(error,"ligne",makeNumber(node->line));
        Value_map_set_name(error,"colonne",makeNumber(node->colone));
    }
    error_jump(error);
}
