/**
 * @file try.c
 * @brief try/catch de l'ancien interpréteur : des cadres setjmp/longjmp.
 *
 *  La machine virtuelle a sa propre façon de faire (src/vm/vm.c) : ce fichier
 *  ne sert qu'à Ceflo_ref.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "include/error.h"
#include "include/ast.h"
#include "include/visitor.h"

try_frame_t *error_try_current;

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

    if(error_try_current == NULL)
        error_node_v(node,format,args);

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
