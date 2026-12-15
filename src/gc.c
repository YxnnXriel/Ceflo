#include <stdlib.h>

#include "include/gc.h"
#include "include/Value.h"
#include "include/scope.h"

#define GC_FIRST_THRESHOLD (1024UL * 1024)

// Une pile de pointeurs qui grandit toute seule
typedef struct{
    gc_object_t **items;
    size_t size;
    size_t capacity;
}gc_stack_t;

static gc_object_t *all_objects;
static size_t bytes_allocated;
static size_t next_collection = GC_FIRST_THRESHOLD;

struct GC_TEMPS{
    gc_stack_t stack;
    struct GC_TEMPS *previous;
    struct GC_TEMPS *next;
};

static gc_stack_t main_temps;
static gc_stack_t *temps = &main_temps;
static gc_temps_t *fiber_temps;      // toutes les piles des fibres vivantes
static gc_temps_t *current_temps;    // NULL : le programme principal
static gc_stack_t roots;
static gc_stack_t gray;

#define MAX_MARKERS 16
static void (*markers[MAX_MARKERS])(void);
static int marker_count;

static pool_t pools[2];   // un réservoir par gc_kind : toutes les valeurs ont la même taille

static void gc_stack_push(gc_stack_t *stack, gc_object_t *object){
    if(stack->size == stack->capacity){
        stack->capacity = stack->capacity == 0 ? 256 : stack->capacity * 2;
        stack->items = ceflo_realloc(stack->items,stack->capacity * sizeof(gc_object_t*));
    }
    stack->items[stack->size] = object;
    stack->size += 1;
}

// Pas de récursion ici : une très longue chaîne d'objets ferait déborder la pile C.
static void gc_mark(void *pointer){
    gc_object_t *object = pointer;
    if(object == NULL || object->marked)
        return;
    object->marked = true;
    gc_stack_push(&gray,object);
}

static void gc_trace_value(value_t *value){
    switch(value->type){
        case LIST:
            for(int i = 0; i < AS_LIST(value)->Size; i++)
                gc_mark(AS_LIST(value)->Item[i]);
            break;
        case MAP:
            for(int i = 0; i < AS_MAP(value)->size; i++){
                gc_mark(AS_MAP(value)->entries[i].key);
                gc_mark(AS_MAP(value)->entries[i].value);
            }
            break;
        case OBJECT:
            gc_mark(value->as.ObjectValue.self);
            gc_mark(value->as.ObjectValue.structure);
            break;
        case FUNCTION:
            gc_mark(value->as.functionValue.closure);
            break;
        case STRUCT:
            gc_mark(value->as.structValue.closure);
            break;
        case ENUM:
            gc_mark(value->as.enumValue.members);
            break;
        case ENUM_VALUE:
            gc_mark(value->as.enumItem.owner);
            break;
        case BUILTIN:
            gc_mark(value->as.builtinValue.bound);
            break;
        case NATIVE:
            if(value->as.nativeValue.klass->trace != NULL)
                value->as.nativeValue.klass->trace(value->as.nativeValue.data);
            break;
        default:
            break;
    }
}

static void gc_trace_scope(scope_t *scope){
    gc_mark(scope->scope_parent);
    for(int i = 0; i < TAB_SIZE; i++){
        for(hash_t *item = scope->variables.TabHash[i]; item != NULL; item = item->next)
            gc_mark(item->value);
    }
}

static void gc_mark_all(void){
    for(size_t i = 0; i < roots.size; i++)
        gc_mark(roots.items[i]);
    for(size_t i = 0; i < main_temps.size; i++)
        gc_mark(main_temps.items[i]);
    for(gc_temps_t *fiber = fiber_temps; fiber != NULL; fiber = fiber->next){
        for(size_t i = 0; i < fiber->stack.size; i++)
            gc_mark(fiber->stack.items[i]);
    }
    for(int i = 0; i < marker_count; i++)
        markers[i]();

    while(gray.size > 0){
        gc_object_t *object = gray.items[--gray.size];
        if(object->kind == GC_VALUE)
            gc_trace_value((value_t*)object);
        else
            gc_trace_scope((scope_t*)object);
    }
}

static size_t gc_object_size(gc_object_t *object){
    if(object->kind == GC_SCOPE)
        return sizeof(scope_t);

    value_t *value = (value_t*)object;
    size_t size = sizeof(value_t);
    if(value->type == STRING)
        size += sizeof(string_t) + (size_t)AS_STRING(value)->lenght;
    if(value->type == LIST)
        size += sizeof(list_t) + (size_t)AS_LIST(value)->Capacity * sizeof(void*);
    if(value->type == MAP)
        size += map_bytes(AS_MAP(value));
    return size;
}

static void gc_free_object(gc_object_t *object){
    if(object->kind == GC_SCOPE){
        freeScope((scope_t*)object);
    }else{
        freeValue((value_t*)object);
    }
    pool_release(&pools[object->kind],object);
}

static void gc_sweep(void){
    gc_object_t **link = &all_objects;
    bytes_allocated = 0;

    while(*link != NULL){
        gc_object_t *object = *link;
        if(object->marked){
            object->marked = false;
            bytes_allocated += gc_object_size(object);
            link = &object->next;
        }else{
            *link = object->next;
            gc_free_object(object);
        }
    }
}

static void gc_collect(void){
    gc_mark_all();
    gc_sweep();
    next_collection = bytes_allocated * 2;
    if(next_collection < GC_FIRST_THRESHOLD)
        next_collection = GC_FIRST_THRESHOLD;
}

void *gc_alloc(size_t size, gc_kind kind){
    #ifdef CEFLO_GC_STRESS
        gc_collect();
    #else
        if(bytes_allocated > next_collection)
            gc_collect();
    #endif

    gc_object_t *object = pool_alloc(&pools[kind],size);
    object->kind = kind;
    object->next = all_objects;
    all_objects = object;
    bytes_allocated += size;

    gc_stack_push(temps,object);
    return object;
}

void gc_add_bytes(size_t bytes){
    bytes_allocated += bytes;
}

size_t gc_temp_mark(void){
    return temps->size;
}

void gc_temp_reset(size_t mark){
    temps->size = mark;
}

void gc_temp_push(void *object){
    gc_stack_push(temps,object);
}

void gc_mark_value(void *object){
    gc_mark(object);
}

void gc_add_marker(void (*marker)(void)){
    for(int i = 0; i < marker_count; i++){
        if(markers[i] == marker)
            return;
    }
    if(marker_count < MAX_MARKERS)
        markers[marker_count++] = marker;
}

gc_temps_t *gc_temps_new(void){
    gc_temps_t *fiber = ceflo_alloc(sizeof(*fiber));
    fiber->next = fiber_temps;
    if(fiber_temps != NULL)
        fiber_temps->previous = fiber;
    fiber_temps = fiber;
    return fiber;
}

gc_temps_t *gc_temps_switch(gc_temps_t *fiber){
    gc_temps_t *old = current_temps;
    current_temps = fiber;
    temps = fiber != NULL ? &fiber->stack : &main_temps;
    return old;
}

void gc_temps_free(gc_temps_t *fiber){
    if(fiber == NULL)
        return;
    if(fiber->previous != NULL)
        fiber->previous->next = fiber->next;
    else
        fiber_temps = fiber->next;
    if(fiber->next != NULL)
        fiber->next->previous = fiber->previous;
    if(current_temps == fiber)
        gc_temps_switch(NULL);
    free(fiber->stack.items);
    free(fiber);
}

void gc_root(void *object){
    gc_stack_push(&roots,object);
}

void gc_free_all(void){
    while(all_objects != NULL){
        gc_object_t *next = all_objects->next;
        gc_free_object(all_objects);
        all_objects = next;
    }
    while(fiber_temps != NULL)
        gc_temps_free(fiber_temps);
    free(main_temps.items);
    free(roots.items);
    free(gray.items);
    main_temps = (gc_stack_t){0};
    temps = &main_temps;
    marker_count = 0;
    roots = (gc_stack_t){0};
    gray = (gc_stack_t){0};
    pool_free_all(&pools[GC_VALUE]);
    pool_free_all(&pools[GC_SCOPE]);
}
