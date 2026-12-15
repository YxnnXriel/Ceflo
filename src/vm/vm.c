/**
 * @file vm.c
 * @brief la machine virtuelle : exécute le bytecode.
 *
 * [NOTE]
 *      vm_run est la boucle d'exécution : elle lit une instruction, fait ce
 *      qu'elle dit, et passe à la suivante. Chaque `case` est court ; ce qui
 *      est rare ou lent (une erreur, une méthode de list...) est dans une
 *      fonction à part.
 *
 *      ip, slots et les constantes de la fonction en cours sont gardés dans
 *      des variables locales : c'est ce qui rend la boucle rapide. Avant tout
 *      ce qui peut afficher une erreur ou rappeler du CeFlo, SYNC() range ip
 *      dans le CallFrame, pour que vm_current_node trouve le bon noeud.
 *
 *      vm_run est réentrante : une native qui appelle vm_call lance une
 *      deuxième boucle, qui s'arrête quand la fonction appelée retourne.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>

#include "vm.h"
#include "memory.h"
#include "natives.h"
#include "error.h"
#include "async.h"

// Défini dans module.c : les instructions OP_IMPORT*, OP_EXPORT.
Value module_import(VM *vm, ObjString *path);
void module_import_name(VM *vm, ObjModule *into, ObjModule *from, ObjString *name);
Value module_import_value(VM *vm, ObjModule *from, ObjString *name);
void module_import_all(VM *vm, ObjModule *into, ObjModule *from);
void module_export(VM *vm, ObjModule *module, ObjString *name);
Value module_namespace(VM *vm, ObjModule *module);

#define TOO_DEEP "trop d'appels imbriqués : la récursion ne s'arrête peut-être jamais"


//                          ===================================== $ERREURS ==============================================


static ast_t *frame_node(CallFrame *frame){
    Chunk *chunk = &frame->closure->function->chunk;
    int offset = (int)(frame->ip - chunk->code) - 1;
    return chunk->nodes[offset < 0 ? 0 : offset];
}

ast_t *vm_current_node(VM *vm){
    if(vm->frame_count == 0)
        return NULL;
    return frame_node(&vm->frames[vm->frame_count - 1]);
}

// Dans la VM, visitor_error ne sert qu'aux erreurs de compilation : elles arrêtent le programme.
void visitor_error(const ast_t *node, const char *format, ...){
    va_list args;
    va_start(args,format);
    error_node_v(node,format,args);
}

static void map_set_name(VM *vm, ObjMap *map, const char *name, Value value){
    map_set(vm,map,OBJ_VAL(string_from(vm,name)),value);
}

// Une erreur du programme devient un map : { message, fichier, ligne, colonne }.
static Value error_map(VM *vm, ast_t *node, const char *message){
    ObjMap *error = map_new(vm);
    map_set_name(vm,error,"message",OBJ_VAL(string_new(vm,message,(int)strlen(message))));
    if(node != NULL && node->file != NULL){
        map_set_name(vm,error,"fichier",OBJ_VAL(string_new(vm,node->file,(int)strlen(node->file))));
        map_set_name(vm,error,"ligne",NUMBER_VAL(node->line));
        map_set_name(vm,error,"colonne",NUMBER_VAL(node->colone));
    }
    return OBJ_VAL(error);
}

static _Noreturn void error_v(VM *vm, ast_t *node, const char *format, va_list args){
    // Personne pour la rattraper : le message s'affiche exactement comme avant.
    if(vm->handler_count == 0)
        error_node_v(node,format,args);

    char text[1024];
    vsnprintf(text,sizeof(text),format,args);
    va_end(args);
    vm_throw(vm,error_map(vm,node,text));
}

Value vm_error_value(VM *vm, ast_t *node, const char *format, ...){
    char text[1024];
    va_list args;
    va_start(args,format);
    vsnprintf(text,sizeof(text),format,args);
    va_end(args);
    return error_map(vm,node,text);
}

void vm_error(VM *vm, const char *format, ...){
    va_list args;
    va_start(args,format);
    error_v(vm,vm_current_node(vm),format,args);
}

void vm_error_at(VM *vm, ast_t *node, const char *format, ...){
    va_list args;
    va_start(args,format);
    error_v(vm,node,format,args);
}

#define error_at(node,...) vm_error_at(vm,(node),__VA_ARGS__)

static Value map_get_name(VM *vm, Value map, const char *name){
    Value value;
    if(IS_MAP(map) && map_get(AS_MAP(map),OBJ_VAL(string_from(vm,name)),&value))
        return value;
    return UNDEFINED_VAL;
}

void vm_fatal_value(VM *vm, ast_t *node, Value value){
    const char *file = node != NULL ? node->file : NULL;
    int line = node != NULL ? node->line : 0;
    int colone = node != NULL ? node->colone : 0;

    // Une erreur relancée garde l'endroit où elle est née.
    Value where = map_get_name(vm,value,"fichier");
    Value at_line = map_get_name(vm,value,"ligne");
    Value at_colone = map_get_name(vm,value,"colonne");
    if(IS_STRING(where) && IS_NUMBER(at_line)){
        const char *known = error_known_file(AS_CSTRING(where));
        file = known != NULL ? known : AS_CSTRING(where);
        line = (int)AS_NUMBER(at_line);
        colone = IS_NUMBER(at_colone) ? (int)AS_NUMBER(at_colone) : 1;
    }

    Value message = map_get_name(vm,value,"message");
    if(!IS_UNDEFINED(message))
        value = message;
    vm_push(vm,value);
    ObjString *text = vm_to_string(vm,value);
    error_print_header("erreur",file,line,colone,text->chars);
    exit(1);
}

//                          ===================================== $RATTRAPAGE ==============================================


static void close_upvalues(VM *vm, Value *last);

static Handler *handler_push(VM *vm, HandlerKind kind){
    if(vm->handler_count == vm->handler_capacity){
        vm->handler_capacity = vm->handler_capacity == 0 ? 16 : vm->handler_capacity * 2;
        vm->handlers = ceflo_realloc(vm->handlers,sizeof(Handler) * (size_t)vm->handler_capacity);
    }
    Handler *handler = &vm->handlers[vm->handler_count++];
    handler->kind = kind;
    handler->frame_count = vm->frame_count;
    handler->stack_index = (int)(vm->stack_top - vm->stack);
    handler->catch_ip = NULL;
    handler->run_depth = vm->run_depth;
    handler->root_count = vm->root_count;
    handler->hold_count = vm->hold_count;
    handler->jump = NULL;
    handler->fiber = NULL;
    return handler;
}

void vm_hold(VM *vm, void (*release)(VM *vm, void *pointer), void *pointer){
    if(vm->hold_count == vm->hold_capacity){
        vm->hold_capacity = vm->hold_capacity == 0 ? 16 : vm->hold_capacity * 2;
        vm->holds = ceflo_realloc(vm->holds,sizeof(Hold) * (size_t)vm->hold_capacity);
    }
    vm->holds[vm->hold_count++] = (Hold){release,pointer};
}

void vm_drop(VM *vm){
    vm->hold_count--;
}

// Ce que les natives traversées par l'erreur avaient confié : rendu, du plus récent au plus ancien.
static void release_holds(VM *vm, int count){
    while(vm->hold_count > count){
        Hold *hold = &vm->holds[--vm->hold_count];
        hold->release(vm,hold->pointer);
    }
}

// La pile et les CallFrame reviennent à ce qu'ils étaient quand le Handler a été posé.
static void unwind(VM *vm, Handler *handler){
    Value *top = vm->stack + handler->stack_index;
    close_upvalues(vm,top);
    vm->frame_count = handler->frame_count;
    vm->stack_top = top;
}

void vm_throw(VM *vm, Value value){
    if(vm->handler_count == 0)
        vm_fatal_value(vm,vm_current_node(vm),value);

    Handler *handler = &vm->handlers[vm->handler_count - 1];
    release_holds(vm,handler->hold_count);
    vm->thrown = value;
    vm->root_count = handler->root_count;
    vm->run_depth = handler->run_depth;

    if(handler->kind == HANDLER_C){
        sigjmp_buf *jump = handler->jump;
        unwind(vm,handler);
        vm->handler_count--;
        siglongjmp(*jump,1);
    }
    siglongjmp(*vm->run_jumps[handler->run_depth],1);
}

bool vm_try_call(VM *vm, Value function, int argc, Value *args, Value *result){
    sigjmp_buf jump;
    handler_push(vm,HANDLER_C)->jump = &jump;
    if(sigsetjmp(jump,0) != 0){
        *result = vm->thrown;
        vm->thrown = NONE_VAL;
        return false;
    }
    *result = vm_call(vm,function,argc,args);
    vm->handler_count--;
    return true;
}

// Un paramètre ou un retour faux se signale là où la fonction a été appelée.
static ast_t *caller_node(VM *vm){
    if(vm->frame_count >= 2)
        return frame_node(&vm->frames[vm->frame_count - 2]);
    return vm->frames[vm->frame_count - 1].closure->function->definition;
}


//                          ===================================== $TYPES ==============================================


static bool is_whole(Value value){
    return IS_NUMBER(value) && AS_NUMBER(value) == trunc(AS_NUMBER(value));
}

// Les types de base se testent ici ; une structure ou une énumération passe par typer_check.
static bool type_matches(VM *vm, ObjModule *module, Value value, TypeRef *type){
    switch(type->kind){
        case TYPE_ANY: return true;
        case TYPE_INT: return is_whole(value);
        case TYPE_FLOAT: return IS_NUMBER(value);
        case TYPE_BOOL: return IS_BOOL(value);
        case TYPE_CHAR: return IS_CHAR(value);
        case TYPE_STR: return IS_STRING(value);
        case TYPE_LIST: return IS_LIST(value);
        case TYPE_MAP: return IS_MAP(value);
        case TYPE_NAMED: return typer_check(vm,module,value,type);
    }
    return false;
}

static void check_type(VM *vm, ObjModule *module, TypeCheck *check, Value value){
    if(type_matches(vm,module,value,&check->type))
        return;

    const char *subject = check->subject->chars;
    const char *expected = check->type.name->chars;
    const char *actual = value_typer_name(value);

    switch(check->kind){
        case CHECK_VARIABLE:
            vm_error(vm,"`%s` est de type %s, pas %s",subject,expected,actual);
        case CHECK_ARGUMENT:
            error_at(caller_node(vm),"`%s` est de type %s, pas %s",subject,expected,actual);
        case CHECK_RETURN:
            error_at(caller_node(vm),"`%s` doit retourner une valeur de type %s, pas %s",subject,expected,actual);
    }
}


//                          ===================================== $APPELS ==============================================


static ObjUpvalue *capture_upvalue(VM *vm, Value *slot){
    ObjUpvalue *previous = NULL;
    ObjUpvalue *upvalue = vm->open_upvalues;
    while(upvalue != NULL && upvalue->location > slot){
        previous = upvalue;
        upvalue = upvalue->next;
    }
    if(upvalue != NULL && upvalue->location == slot)
        return upvalue;

    ObjUpvalue *created = upvalue_new(vm,slot);
    created->next = upvalue;
    if(previous == NULL)
        vm->open_upvalues = created;
    else
        previous->next = created;
    return created;
}

// Les variables capturées qui quittent la pile gardent leur valeur dans l'upvalue.
static void close_upvalues(VM *vm, Value *last){
    while(vm->open_upvalues != NULL && vm->open_upvalues->location >= last){
        ObjUpvalue *upvalue = vm->open_upvalues;
        upvalue->closed = *upvalue->location;
        upvalue->location = &upvalue->closed;
        vm->open_upvalues = upvalue->next;
    }
}

//                          ===================================== $FIBRES ==============================================


#define FIBER_MAX_DEPTH 1000    // des fonctions async qui s'appellent sans jamais attendre

static Fiber *fiber_new(VM *vm, FiberKind kind, ObjPromise *promise){
    Fiber *fiber = ceflo_alloc(sizeof(Fiber));
    memset(fiber,0,sizeof(Fiber));
    fiber->kind = kind;
    fiber->state = FIBER_RUNNING;
    fiber->promise = promise;
    fiber->next_all = vm->fibers;
    if(vm->fibers != NULL)
        vm->fibers->previous_all = fiber;
    vm->fibers = fiber;
    return fiber;
}

static void fiber_destroy(VM *vm, Fiber *fiber){
    if(fiber->previous_all != NULL)
        fiber->previous_all->next_all = fiber->next_all;
    else
        vm->fibers = fiber->next_all;
    if(fiber->next_all != NULL)
        fiber->next_all->previous_all = fiber->previous_all;
    free(fiber->frames);
    free(fiber->values);
    free(fiber->handlers);
    free(fiber);
}

// La fibre se met à tourner : son Handler marque où commencent ses CallFrame et ses valeurs.
static void fiber_enter(VM *vm, Fiber *fiber, int frame_count, Value *slots){
    Handler *handler = handler_push(vm,HANDLER_FIBER);
    handler->frame_count = frame_count;
    handler->stack_index = (int)(slots - vm->stack);
    handler->fiber = fiber;
    fiber->handler = vm->handler_count - 1;
    fiber->parent = vm->fiber;
    fiber->state = FIBER_RUNNING;
    vm->fiber = fiber;
    vm->fiber_depth++;
}

// La fibre a fini : son Handler est retiré. Elle est libérée, sauf si un appel C l'attend (held).
static void fiber_leave(VM *vm, Fiber *fiber, FiberState state){
    vm->handler_count = fiber->handler;
    vm->fiber = fiber->parent;
    vm->fiber_depth--;
    fiber->state = state;
}

static void fiber_finish(VM *vm, Fiber *fiber){
    fiber_leave(vm,fiber,FIBER_DONE);
    if(!fiber->held)
        fiber_destroy(vm,fiber);
}

/*
    `await` : ce qui appartient à la fibre quitte la pile. Ses CallFrame sont
    au-dessus de handler->frame_count, ses valeurs au-dessus de
    handler->stack_index ; les upvalues ouvertes qui pointent dans ces valeurs
    forment le début de vm->open_upvalues (la liste va du haut vers le bas).
*/
static void fiber_suspend(VM *vm, Fiber *fiber){
    Handler *handler = &vm->handlers[fiber->handler];
    int frame_base = handler->frame_count;
    int stack_base = handler->stack_index;
    Value *values = vm->stack + stack_base;

    fiber->frame_count = vm->frame_count - frame_base;
    fiber->frames = ceflo_realloc(fiber->frames,sizeof(SavedFrame) * (size_t)(fiber->frame_count > 0 ? fiber->frame_count : 1));
    for(int i = 0; i < fiber->frame_count; i++){
        CallFrame *frame = &vm->frames[frame_base + i];
        fiber->frames[i] = (SavedFrame){frame->closure,frame->ip,(int)(frame->slots - values)};
    }

    fiber->value_count = (int)(vm->stack_top - values);
    fiber->values = ceflo_realloc(fiber->values,sizeof(Value) * (size_t)(fiber->value_count > 0 ? fiber->value_count : 1));
    memcpy(fiber->values,values,sizeof(Value) * (size_t)fiber->value_count);

    fiber->handler_count = vm->handler_count - fiber->handler - 1;
    fiber->handlers = ceflo_realloc(fiber->handlers,sizeof(Handler) * (size_t)(fiber->handler_count > 0 ? fiber->handler_count : 1));
    for(int i = 0; i < fiber->handler_count; i++){
        Handler saved = vm->handlers[fiber->handler + 1 + i];
        saved.frame_count -= frame_base;
        saved.stack_index -= stack_base;
        fiber->handlers[i] = saved;
    }

    ObjUpvalue *last = NULL;
    for(ObjUpvalue *upvalue = vm->open_upvalues; upvalue != NULL && upvalue->location >= values; upvalue = upvalue->next){
        upvalue->location = fiber->values + (upvalue->location - values);
        last = upvalue;
    }
    if(last != NULL){
        fiber->upvalues = vm->open_upvalues;
        vm->open_upvalues = last->next;
        last->next = NULL;
    }else{
        fiber->upvalues = NULL;
    }

    vm->frame_count = frame_base;
    vm->stack_top = values;
    fiber_leave(vm,fiber,FIBER_SUSPENDED);
}

// Remet la fibre en haut de la pile ; le vm_run qui la reprend commence à frame_base.
static int fiber_restore(VM *vm, Fiber *fiber){
    if(vm->frame_count + fiber->frame_count >= FRAMES_MAX ||
       vm->stack_top - vm->stack + fiber->value_count > STACK_MAX - 512)
        vm_error(vm,TOO_DEEP);

    int frame_base = vm->frame_count;
    Value *values = vm->stack_top;
    memcpy(values,fiber->values,sizeof(Value) * (size_t)fiber->value_count);
    vm->stack_top = values + fiber->value_count;

    for(int i = 0; i < fiber->frame_count; i++){
        CallFrame *frame = &vm->frames[vm->frame_count++];
        frame->closure = fiber->frames[i].closure;
        frame->ip = fiber->frames[i].ip;
        frame->slots = values + fiber->frames[i].slot;
    }

    if(fiber->upvalues != NULL){
        ObjUpvalue *last = NULL;
        for(ObjUpvalue *upvalue = fiber->upvalues; upvalue != NULL; upvalue = upvalue->next){
            upvalue->location = values + (upvalue->location - fiber->values);
            last = upvalue;
        }
        last->next = vm->open_upvalues;
        vm->open_upvalues = fiber->upvalues;
        fiber->upvalues = NULL;
    }

    fiber_enter(vm,fiber,frame_base,values);
    for(int i = 0; i < fiber->handler_count; i++){
        Handler *handler = handler_push(vm,HANDLER_TRY);
        *handler = fiber->handlers[i];
        handler->frame_count += frame_base;
        handler->stack_index += (int)(values - vm->stack);
        handler->run_depth = vm->run_depth;
        handler->root_count = vm->root_count;
        handler->hold_count = vm->hold_count;
    }
    fiber->frame_count = fiber->value_count = fiber->handler_count = 0;
    return frame_base;
}

static void call_closure(VM *vm, ObjClosure *closure, int argc){
    ObjFunction *function = closure->function;
    if(argc != function->arity){
        vm_error(vm,"`%s` prend %d argument(s), mais en reçoit %d",
            function->name != NULL ? function->name->chars : "?",function->arity,argc);
    }
    if(vm->frame_count == FRAMES_MAX || vm->stack_top - vm->stack > STACK_MAX - 512)
        vm_error(vm,TOO_DEEP);

    Value *slots = vm->stack_top - argc - 1;
    // Une fonction async démarre une fibre, qui tourne tout de suite jusqu'à son premier await.
    if(function->is_async){
        if(vm->fiber_depth >= FIBER_MAX_DEPTH)
            vm_error(vm,"trop d'appels async imbriqués : la récursion ne s'arrête peut-être jamais");
        Fiber *fiber = fiber_new(vm,FIBER_ASYNC,promise_new(vm));
        fiber_enter(vm,fiber,vm->frame_count,slots);
    }

    CallFrame *frame = &vm->frames[vm->frame_count++];
    frame->closure = closure;
    frame->ip = function->chunk.code;
    frame->slots = slots;
}

/*
    La pile contient [case0 a1..an]. Appelle `callee` : une closure ouvre un
    nouveau CallFrame (retourne true), une native s'exécute tout de suite et
    laisse son résultat à la place de case0 (retourne false).
*/
static bool call_value(VM *vm, Value callee, int argc){
    if(IS_OBJ(callee)){
        switch(OBJ_TYPE(callee)){
            case OBJ_CLOSURE:
                call_closure(vm,AS_CLOSURE(callee),argc);
                return true;
            case OBJ_NATIVE:{
                Value result = AS_NATIVE(callee)->function(vm,argc,vm->stack_top - argc);
                vm->stack_top -= argc + 1;
                vm_push(vm,result);
                return false;
            }
            case OBJ_BOUND_METHOD:{
                ObjBoundMethod *bound = AS_BOUND_METHOD(callee);
                vm->stack_top[-argc - 1] = bound->receiver;
                return call_value(vm,bound->method,argc);
            }
            default:
                break;
        }
    }
    vm_error(vm,"%s n'est pas une fonction",value_type_name(callee));
}

// call_argc >= 0 : vm_run appelle d'abord `callee` (déjà sur la pile avec ses arguments), sous sa propre reprise.
static Value vm_run(VM *vm, int base, Value callee, int call_argc, bool throw_first, Value thrown);

// Appelle `function` avec `first` en case 0 (self, ou la fonction elle-même).
static Value call_from_c(VM *vm, Value first, Value function, int argc, Value *args){
    if(ceflo_stack_exceeded())
        vm_error(vm,TOO_DEEP);

    Value *top = vm->stack_top;
    vm_push(vm,first);
    for(int i = 0; i < argc; i++)
        vm_push(vm,args[i]);

    // Le vm_run qui va tourner a sa profondeur dès maintenant : une fibre démarrée
    // par call_value y range son Handler.
    vm->run_depth++;
    int base = vm->frame_count;
    Value result = vm_run(vm,base,function,argc,false,NONE_VAL);
    vm->run_depth--;
    vm->stack_top = top;
    return result;
}

ObjPromise *vm_spawn(VM *vm, Value function, int argc, Value *args, ObjPromise *target){
    if(ceflo_stack_exceeded())
        vm_error(vm,TOO_DEEP);
    if(target == NULL)
        target = promise_new(vm);

    Value *top = vm->stack_top;
    vm_push(vm,OBJ_VAL(target));        // gardée en vie
    vm_push(vm,function);
    for(int i = 0; i < argc; i++)
        vm_push(vm,args[i]);

    vm->run_depth++;
    int base = vm->frame_count;
    Fiber *fiber = fiber_new(vm,FIBER_CALL,target);
    fiber->held = true;
    fiber_enter(vm,fiber,base,top + 1);
    Value result = vm_run(vm,base,function,argc,false,NONE_VAL);
    vm->run_depth--;

    // Retournée normalement : sinon elle attend (await) ou elle a fini sur une erreur.
    if(fiber->state == FIBER_RUNNING){
        fiber_leave(vm,fiber,FIBER_DONE);
        promise_resolve(vm,target,result);
    }
    if(fiber->state == FIBER_DONE)
        fiber_destroy(vm,fiber);
    else
        fiber->held = false;
    vm->stack_top = top;
    return target;
}

void vm_fiber_resume(VM *vm, Fiber *fiber, ObjPromise *awaited){
    if(ceflo_stack_exceeded())
        vm_error(vm,TOO_DEEP);

    Value *top = vm->stack_top;
    vm_push(vm,OBJ_VAL(awaited));
    vm->run_depth++;
    int base = fiber_restore(vm,fiber);
    fiber->held = true;

    Value result;
    if(awaited->state == PROMISE_FULFILLED){
        vm_push(vm,awaited->value);
        result = vm_run(vm,base,NONE_VAL,-1,false,NONE_VAL);
    }else{
        result = vm_run(vm,base,NONE_VAL,-1,true,awaited->value);
    }
    vm->run_depth--;

    if(fiber->state == FIBER_RUNNING){
        fiber_leave(vm,fiber,FIBER_DONE);
        promise_resolve(vm,fiber->promise,result);
    }
    if(fiber->state == FIBER_DONE)
        fiber_destroy(vm,fiber);
    else
        fiber->held = false;
    vm->stack_top = top;
}

Value vm_call(VM *vm, Value function, int argc, Value *args){
    return call_from_c(vm,function,function,argc,args);
}


//                          ===================================== $OBJETS ==============================================


Value vm_new_instance(VM *vm, ObjStruct *structure, int argc, Value *args){
    Value init = argc < 8 ? structure->inits[argc] : NONE_VAL;
    if(IS_NONE(init) && argc > 0)
        vm_error(vm,"`%s` n'a pas de __init__ qui prend %d argument(s)",structure->name->chars,argc);

    Value instance = OBJ_VAL(instance_new(vm,structure));
    vm_push(vm,instance);   // gardé en vie pendant les appels
    if(!IS_NONE(structure->fields_init))
        call_from_c(vm,instance,structure->fields_init,0,NULL);
    if(!IS_NONE(init))
        call_from_c(vm,instance,init,argc,args);
    vm_pop(vm);
    return instance;
}

// Une structure désignée par son nom (une globale) ou par sa valeur.
// NULL : le nom désigne le map `Promise` (new Promise(f)). Une globale du fichier le cache.
static ObjStruct *find_struct(VM *vm, ObjModule *module, Value value, ObjString *name){
    if(IS_STRING(value)){
        Value index;
        ObjString *global = AS_STRING(value);
        value = UNDEFINED_VAL;
        if(table_get(&module->indexes,global,&index))
            value = module->globals.values[(int)AS_NUMBER(index)];
        else
            table_get(&vm->builtins,global,&value);
    }
    if(IS_STRUCT(value))
        return AS_STRUCT(value);
    if(IS_MAP(value) && AS_MAP(value) == AS_MAP(vm->promise_global))
        return NULL;
    if(IS_ENUM(value))
        vm_error(vm,"`%s` est une énumération : ses valeurs existent déjà",name->chars);
    vm_error(vm,"la structure `%s` n'est pas définie",name->chars);
}

static Value new_struct(VM *vm, ObjStruct *model){
    ObjStruct *structure = struct_new(vm,model->name,model->definition,model->field_count);
    int count = model->field_count;
    if(count > 0){
        memcpy(structure->field_names,model->field_names,sizeof(ObjString*) * count);
        memcpy(structure->field_types,model->field_types,sizeof(TypeRef) * count);
        memcpy(structure->field_is_const,model->field_is_const,sizeof(bool) * count);
    }
    return OBJ_VAL(structure);
}

// Chaque exécution de la définition crée une énumération, avec ses propres éléments.
static Value new_enum(VM *vm, ObjEnum *model){
    ObjEnum *enumeration = enum_new(vm,model->name,model->definition,model->count);
    for(int i = 0; i < model->count; i++)
        enumeration->items[i] = enum_value_new(vm,enumeration,model->items[i]->name,model->items[i]->value);
    return OBJ_VAL(enumeration);
}

static void define_method(VM *vm, ObjStruct *structure, ObjString *name, Value method){
    if(name == vm->name_init)
        structure->inits[AS_CLOSURE(method)->function->arity] = method;
    else if(name == vm->name_str)
        structure->str_method = method;
    else if(name == vm->name_cast)
        structure->cast_method = method;
    else{
        table_set(&structure->methods,name,method);
        vm->method_epoch += 1;
    }
}

static ObjEnumValue *enum_find(ObjEnum *enumeration, ObjString *name){
    for(int i = 0; i < enumeration->count; i++){
        if(enumeration->items[i]->name == name)
            return enumeration->items[i];
    }
    return NULL;
}

// o.nom quand o n'est pas un objet dont `nom` est un attribut.
static Value get_field_slow(VM *vm, Value object, ObjString *name){
    if(IS_INSTANCE(object)){
        Value method;
        if(table_get(&AS_INSTANCE(object)->structure->methods,name,&method))
            return OBJ_VAL(bound_method_new(vm,object,method));
        vm_error(vm,"`%s` n'a pas d'attribut `%s`",value_type_name(object),name->chars);
    }

    if(IS_MAP(object)){
        Value value;
        return map_get(AS_MAP(object),OBJ_VAL(name),&value) ? value : NONE_VAL;
    }

    if(IS_ENUM(object)){
        ObjEnumValue *item = enum_find(AS_ENUM(object),name);
        if(item == NULL)
            vm_error(vm,"`%s` n'a pas de valeur `%s`",AS_ENUM(object)->name->chars,name->chars);
        return OBJ_VAL(item);
    }

    if(IS_PROMISE(object))
        return async_promise_field(vm,AS_PROMISE(object),name);

    if(IS_GENERIC(object) && AS_GENERIC(object)->klass != NULL){
        const NativeClass *klass = AS_GENERIC(object)->klass;
        Value value;
        if(klass->get != NULL && klass->get(vm,object,name,&value))
            return value;
        vm_error(vm,"`%s` n'a pas d'attribut `%s`",klass->name,name->chars);
    }

    if(IS_ENUM_VALUE(object)){
        if(strcmp(name->chars,"name") == 0)
            return OBJ_VAL(AS_ENUM_VALUE(object)->name);
        if(strcmp(name->chars,"value") == 0)
            return AS_ENUM_VALUE(object)->value;
        vm_error(vm,"`%s` n'a pas d'attribut `%s`",value_type_name(object),name->chars);
    }

    vm_error(vm,"%s n'a pas d'attribut `%s`",value_type_name(object),name->chars);
}

static void set_field_slow(VM *vm, Value object, ObjString *name, Value value){
    if(IS_MAP(object)){
        map_set(vm,AS_MAP(object),OBJ_VAL(name),value);
        return;
    }
    if(IS_ENUM(object) || IS_ENUM_VALUE(object))
        vm_error(vm,"une énumération ne se modifie pas");
    if(IS_INSTANCE(object)){
        Value method;
        if(table_get(&AS_INSTANCE(object)->structure->methods,name,&method))
            vm_error(vm,"`%s` n'est pas un attribut",name->chars);
        vm_error(vm,"`%s` n'a pas d'attribut `%s`",value_type_name(object),name->chars);
    }
    vm_error(vm,"%s n'a pas d'attribut `%s`",value_type_name(object),name->chars);
}

// Un attribut typé ou constant : la closure qui initialise les attributs peut écrire une constante.
static void check_field(VM *vm, ObjModule *module, ObjInstance *instance, int index, Value value){
    ObjStruct *structure = instance->structure;
    if(structure->field_is_const[index]){
        ObjClosure *current = vm->frames[vm->frame_count - 1].closure;
        if(IS_NONE(structure->fields_init) || AS_CLOSURE(structure->fields_init) != current)
            vm_error(vm,"`%s` est une constante",structure->field_names[index]->chars);
    }
    TypeRef *type = &structure->field_types[index];
    if(!type_matches(vm,module,value,type)){
        vm_error(vm,"`%s` est de type %s, pas %s",
            structure->field_names[index]->chars,type->name->chars,value_typer_name(value));
    }
}

/*
    o.nom(args) : la pile contient [o a1..an]. Retourne true si un CallFrame
    a été ouvert. Même ordre que l'ancien interpréteur : une fonction rangée
    dans un map, un attribut, une méthode de la structure, puis les méthodes
    de list, map, str et enum.
*/
// `cache` retient ce qui a été trouvé, pour le prochain passage du même OP_INVOKE.
static bool invoke(VM *vm, ObjString *name, int argc, ast_t *name_node, InvokeCache *cache){
    Value receiver = vm->stack_top[-argc - 1];

    if(IS_INSTANCE(receiver)){
        ObjInstance *instance = AS_INSTANCE(receiver);
        int index = struct_field_index(instance->structure,name);
        if(index >= 0){
            *cache = (InvokeCache){.type = OBJ_INSTANCE, .structure = instance->structure,
                                   .epoch = vm->method_epoch, .field = index, .method = NONE_VAL};
            vm->stack_top[-argc - 1] = instance->fields[index];
            return call_value(vm,instance->fields[index],argc);
        }
        Value method;
        if(!table_get(&instance->structure->methods,name,&method))
            error_at(name_node,"`%s` n'a pas de méthode `%s`",value_type_name(receiver),name->chars);
        *cache = (InvokeCache){.type = OBJ_INSTANCE, .structure = instance->structure,
                               .epoch = vm->method_epoch, .field = -1, .method = method};
        return call_value(vm,method,argc);
    }

    if(IS_MAP(receiver)){
        Value held;
        if(map_get(AS_MAP(receiver),OBJ_VAL(name),&held) &&
           (IS_CLOSURE(held) || IS_NATIVE(held) || IS_BOUND_METHOD(held))){
            vm->stack_top[-argc - 1] = held;
            return call_value(vm,held,argc);
        }
    }

    // Une promesse a ses propres méthodes (async.h) : elle n'entre pas dans le cache.
    if(IS_PROMISE(receiver)){
        bool found = false;
        Value result = async_promise_method(vm,AS_PROMISE(receiver),name,argc,vm->stack_top - argc,&found);
        if(!found)
            error_at(name_node,"%s n'a pas de méthode `%s`",value_type_name(receiver),name->chars);
        vm->stack_top -= argc + 1;
        vm_push(vm,result);
        return false;
    }

    NativeMethod native = natives_find_method(receiver,name);
    if(native == NULL)
        error_at(name_node,"%s n'a pas de méthode `%s`",value_type_name(receiver),name->chars);
    // Un map peut ranger une fonction sous ce nom plus tard : il n'entre pas dans le cache.
    // Deux classes natives sont toutes deux OBJ_GENERIC : le cache les confondrait.
    if(!IS_MAP(receiver) && !IS_GENERIC(receiver))
        *cache = (InvokeCache){.type = OBJ_TYPE(receiver), .native = native, .field = -1, .method = NONE_VAL};
    Value result = native(vm,receiver,argc,vm->stack_top - argc);
    vm->stack_top -= argc + 1;
    vm_push(vm,result);
    return false;
}


//                          ===================================== $INDEX ==============================================


static int get_index(VM *vm, Value index, int size){
    if(!IS_NUMBER(index))
        vm_error(vm,"un index doit être un nombre, pas %s",value_type_name(index));

    double position = AS_NUMBER(index);
    if(position != floor(position))
        vm_error(vm,"un index doit être un entier");
    if(position < 0 || position >= size)
        vm_error(vm,"l'index %.0f n'existe pas (taille : %d)",position,size);

    return (int)position;
}

static void check_map_key(VM *vm, Value key){
    if(!map_key_is_valid(key))
        vm_error(vm,"une clé de map doit être str, number ou un élément d'énumération, pas %s",value_type_name(key));
}

static Value get_index_slow(VM *vm, Value container, Value index){
    if(IS_LIST(container))
        return AS_LIST(container)->items[get_index(vm,index,AS_LIST(container)->count)];
    if(IS_STRING(container))
        return CHAR_VAL(AS_CSTRING(container)[get_index(vm,index,AS_STRING(container)->length)]);
    if(IS_MAP(container)){
        check_map_key(vm,index);
        Value value;
        return map_get(AS_MAP(container),index,&value) ? value : NONE_VAL;
    }
    vm_error(vm,"%s ne s'utilise pas avec `[ ]`",value_type_name(container));
}

// s[i] = 'x' : une chaîne ne change jamais, on en crée une nouvelle.
static Value set_char(VM *vm, ObjString *string, int index, Value value){
    char carac = '\0';
    if(IS_CHAR(value))
        carac = AS_CHAR(value);
    else if(IS_NUMBER(value))
        carac = isfinite(AS_NUMBER(value)) ? (char)(int)fmod(AS_NUMBER(value),256) : '\0';
    else
        vm_error(vm,"un caractère de chaîne reçoit un char, pas %s",value_type_name(value));

    char *copy = malloc((size_t)string->length + 1);
    memcpy(copy,string->chars,(size_t)string->length + 1);
    copy[index] = carac;
    ObjString *result = string_new(vm,copy,string->length);
    free(copy);
    return OBJ_VAL(result);
}

// Retourne true pour une liste ou un map (c'est fini) ; false pour une chaîne, dont la copie est sur la pile.
static bool set_index(VM *vm, Value container, Value index, Value value){
    if(IS_LIST(container)){
        AS_LIST(container)->items[get_index(vm,index,AS_LIST(container)->count)] = value;
        return true;
    }
    if(IS_MAP(container)){
        check_map_key(vm,index);
        map_set(vm,AS_MAP(container),index,value);
        return true;
    }
    if(IS_STRING(container)){
        int position = get_index(vm,index,AS_STRING(container)->length);
        vm_push(vm,set_char(vm,AS_STRING(container),position,value));
        return false;
    }
    vm_error(vm,"%s ne s'utilise pas avec `[ ]`",value_type_name(container));
}


//                          ===================================== $DIVERS ==============================================


static Value make_list(VM *vm, int count){
    ObjList *list = list_new(vm);
    for(int i = count; i > 0; i--)
        list_append(vm,list,vm->stack_top[-i]);
    vm->stack_top -= count;
    return OBJ_VAL(list);
}

static Value make_map(VM *vm, int count){
    ObjMap *map = map_new(vm);
    Value *pairs = vm->stack_top - 2 * count;
    for(int i = 0; i < count; i++){
        check_map_key(vm,pairs[2 * i]);
        map_set(vm,map,pairs[2 * i],pairs[2 * i + 1]);
    }
    vm->stack_top = pairs;
    return OBJ_VAL(map);
}

// format("a${x}b") : chaque morceau devient du texte, sur la pile pour rester en vie.
static Value format(VM *vm, int count){
    Value *parts = vm->stack_top - count;
    size_t length = 0;
    for(int i = 0; i < count; i++){
        if(!IS_STRING(parts[i]))
            parts[i] = OBJ_VAL(vm_to_string(vm,parts[i]));
        length += (size_t)AS_STRING(parts[i])->length;
    }

    if(length > (size_t)INT32_MAX)
        vm_error(vm,"chaîne trop longue");

    // Un texte court est interné par string_new ; un long s'écrit directement dans sa chaîne.
    char small[64];
    ObjString *result = length < sizeof(small) ? NULL : string_reserve(vm,(int)length);
    char *text = result != NULL ? result->chars : small;
    size_t at = 0;
    for(int i = 0; i < count; i++){
        memcpy(text + at,AS_CSTRING(parts[i]),(size_t)AS_STRING(parts[i])->length);
        at += (size_t)AS_STRING(parts[i])->length;
    }
    if(result == NULL)
        result = string_new(vm,small,(int)length);
    vm->stack_top = parts;
    return OBJ_VAL(result);
}

static Value negate(VM *vm, Value value){
    if(IS_BOOL(value))
        return NUMBER_VAL(-(double)AS_BOOL(value));
    if(IS_CHAR(value))
        return NUMBER_VAL(-(double)AS_CHAR(value));
    vm_error(vm,"l'opérateur `-` ne s'applique pas à %s",value_type_name(value));
}

// OP_GET_GLOBAL d'une globale pas encore définie : un builtin du même nom, sinon une erreur.
static Value undefined_global(VM *vm, ObjModule *module, int index){
    Value value;
    if(table_get(&vm->builtins,module->names[index],&value))
        return value;
    vm_error(vm,"`%s` n'est pas définie",module->names[index]->chars);
}

static void set_global(VM *vm, ObjModule *module, int index, Value value){
    ObjString *name = module->names[index];
    if(IS_UNDEFINED(module->globals.values[index]))
        vm_error(vm,"`%s` n'est pas définie",name->chars);
    if(module->is_const[index])
        vm_error(vm,"`%s` est une constante",name->chars);
    TypeRef *type = &module->types[index];
    if(!type_matches(vm,module,value,type))
        vm_error(vm,"`%s` est de type %s, pas %s",name->chars,type->name->chars,value_typer_name(value));
    module->globals.values[index] = value;
}


//                          ===================================== $FOR IN ==============================================


// Les clés d'un map sont relevées avant le premier tour.
static Value iter_prep(VM *vm, Value container){
    if(IS_MAP(container)){
        ObjMap *map = AS_MAP(container);
        ObjList *keys = list_new(vm);
        for(int i = 0; i < map->size; i++){
            if(!IS_UNDEFINED(map->entries[i].key))
                list_append(vm,keys,map->entries[i].key);
        }
        return OBJ_VAL(keys);
    }
    if(IS_LIST(container) || IS_STRING(container))
        return NONE_VAL;
    vm_error(vm,"%s ne se parcourt pas avec `for ... in`",value_type_name(container));
}

/*
    Un tour de for ... in : la pile contient [c clés i]. Pose la ou les
    variables du tour et retourne true, ou false si le parcours est fini.
    La taille d'une liste est relue à chaque tour : le corps peut la modifier.
*/
static bool iter_next(VM *vm, int count){
    Value *state = vm->stack_top - 3;
    Value container = state[0];
    int i = (int)AS_NUMBER(state[2]);
    Value first, second;

    if(IS_LIST(container)){
        if(i >= AS_LIST(container)->count)
            return false;
        first = NUMBER_VAL(i);
        second = AS_LIST(container)->items[i];
        i += 1;
    }else if(IS_STRING(container)){
        if(i >= AS_STRING(container)->length)
            return false;
        first = NUMBER_VAL(i);
        second = CHAR_VAL(AS_CSTRING(container)[i]);
        i += 1;
    }else{
        // Une clé enlevée pendant le parcours est sautée.
        ObjList *keys = AS_LIST(state[1]);
        for(;;){
            if(i >= keys->count)
                return false;
            first = keys->items[i++];
            if(map_get(AS_MAP(container),first,&second))
                break;
        }
        // Avec une seule variable, un map donne ses clés.
        if(count == 1)
            second = first;
    }

    state[2] = NUMBER_VAL(i);
    if(count == 2)
        vm_push(vm,first);
    vm_push(vm,second);
    return true;
}


// `a % b` avec deux nombres, b non nul : le résultat de fmod. Deux entiers
// passent par le `%` du processeur, bien plus rapide ; le signe du résultat
// est celui de a dans les deux cas (fmod(-3, 3) donne -0, on le garde).
#define MODULO_INT_MAX 9007199254740992.0     // 2^53 : au-delà, un double n'est plus un entier exact
static inline double modulo(double a, double b){
    if(a > -MODULO_INT_MAX && a < MODULO_INT_MAX && b > -MODULO_INT_MAX && b < MODULO_INT_MAX){
        int64_t ia = (int64_t)a, ib = (int64_t)b;
        if((double)ia == a && (double)ib == b){
            // La division 32 bits est plusieurs fois plus rapide que la 64 bits.
            int64_t r = ia == (int32_t)ia && ib == (int32_t)ib && ib != -1 ? (int32_t)ia % (int32_t)ib : ia % ib;
            if(r == 0 && signbit(a))
                return -0.0;
            return (double)r;
        }
    }
    return fmod(a,b);
}


// `a + b` pour `a += b`. Une chaîne plus un texte ou un char : si a est unique
// (voir ObjString), le texte s'ajoute dans la place qui reste, sinon dans une
// nouvelle chaîne unique qui en garde pour la suite (sa place double à chaque
// fois : `s += x` en boucle coûte alors un temps linéaire, pas quadratique).
// Tout le reste est le `+` ordinaire.
static Value append(VM *vm, Value a, Value b){
    if(!IS_STRING(a) || !(IS_STRING(b) || IS_CHAR(b)))
        return vm_binary(vm,OP_ADD,a,b);

    ObjString *string = AS_STRING(a);
    char character = IS_CHAR(b) ? AS_CHAR(b) : 0;
    const char *added = IS_CHAR(b) ? &character : AS_CSTRING(b);
    size_t added_length = IS_CHAR(b) ? 1 : (size_t)AS_STRING(b)->length;
    size_t length = (size_t)string->length + added_length;
    if(length > (size_t)INT32_MAX)
        vm_error(vm,"chaîne trop longue");

    if(string->unique && length <= (size_t)string->capacity){
        memcpy(string->chars + string->length,added,added_length);
        string->length = (int)length;
        string->chars[length] = '\0';
        string->hash = 0;
        return a;
    }

    size_t capacity = length;
    if(string->unique){
        capacity = (size_t)string->capacity * 2;
        if(capacity < length)
            capacity = length;
        if(capacity > (size_t)INT32_MAX)
            capacity = (size_t)INT32_MAX;
    }
    // a et b restent sur la pile (ou dans la variable) si le GC passe ici.
    ObjString *result = string_reserve_capacity(vm,(int)length,(int)capacity);
    memcpy(result->chars,string->chars,(size_t)string->length);
    memcpy(result->chars + string->length,added,added_length);
    result->unique = true;
    return OBJ_VAL(result);
}


//                          ===================================== $BOUCLE ==============================================


#ifdef CEFLO_GC_STRESS
    #define SAFEPOINT() gc_safepoint(vm)
#else
    #define SAFEPOINT() do{ if(vm->bytes_allocated > vm->next_gc) gc_safepoint(vm); }while(0)
#endif

#if defined(__GNUC__) || defined(__clang__)
    #define USE_COMPUTED_GOTO 1
#endif

static Value vm_execute(VM *vm, int base){
    CallFrame *frame;
    uint8_t *ip;
    Value *slots;
    Value *constants;
    ObjModule *module;

    #define LOAD_FRAME() do{                                            \
        frame = &vm->frames[vm->frame_count - 1];                       \
        ip = frame->ip;                                                 \
        slots = frame->slots;                                           \
        constants = frame->closure->function->chunk.constants.values;   \
        module = frame->closure->function->module;                      \
    }while(0)

    #define SYNC() (frame->ip = ip)
    #define READ_BYTE() (*ip++)
    #define READ_SHORT() (ip += 2,(uint16_t)((ip[-2] << 8) | ip[-1]))
    #define READ_CONSTANT() (constants[READ_SHORT()])
    #define READ_STRING() AS_STRING(READ_CONSTANT())
    #define PUSH(v) vm_push(vm,(v))
    #define POP() vm_pop(vm)
    #define PEEK(n) (vm->stack_top[-1 - (n)])

    // Un appel ou un retour : on reprend la fonction qui est maintenant en haut.
    #define CALLED(opened) do{ if(opened){ LOAD_FRAME(); SAFEPOINT(); } }while(0)

    // Deux nombres : le cas rapide. Le reste suit vm_binary.
    #define BINARY(op,result) do{                                       \
        Value b = PEEK(0), a = PEEK(1);                                 \
        if(IS_NUMBER(a) && IS_NUMBER(b)){                               \
            vm->stack_top -= 1;                                         \
            vm->stack_top[-1] = result;                                 \
        }else{                                                          \
            SYNC();                                                     \
            Value r = vm_binary(vm,op,a,b);                             \
            vm->stack_top -= 1;                                         \
            vm->stack_top[-1] = r;                                      \
        }                                                               \
    }while(0)
    #define NUM_A AS_NUMBER(a)
    #define NUM_B AS_NUMBER(b)

    #ifdef USE_COMPUTED_GOTO
        #define LABEL(op) [op] = &&L_##op
        static void *labels[OP_COUNT] = {
            LABEL(OP_CONSTANT), LABEL(OP_NONE), LABEL(OP_TRUE), LABEL(OP_FALSE),
            LABEL(OP_POP), LABEL(OP_DUP), LABEL(OP_DUP2),
            LABEL(OP_GET_LOCAL), LABEL(OP_SET_LOCAL), LABEL(OP_GET_UPVALUE), LABEL(OP_SET_UPVALUE),
            LABEL(OP_GET_GLOBAL), LABEL(OP_SET_GLOBAL), LABEL(OP_DEFINE_GLOBAL), LABEL(OP_GET_BUILTIN),
            LABEL(OP_CLOSE_UPVALUE), LABEL(OP_CHECK_TYPE),
            LABEL(OP_ADD), LABEL(OP_SUBTRACT), LABEL(OP_MULTIPLY), LABEL(OP_DIVIDE), LABEL(OP_MODULO),
            LABEL(OP_EQUAL), LABEL(OP_NOT_EQUAL), LABEL(OP_LESS), LABEL(OP_LESS_EQUAL),
            LABEL(OP_GREATER), LABEL(OP_GREATER_EQUAL), LABEL(OP_NEGATE), LABEL(OP_NOT), LABEL(OP_TO_BOOL),
            LABEL(OP_JUMP), LABEL(OP_JUMP_IF_FALSE), LABEL(OP_LOOP),
            LABEL(OP_CALL), LABEL(OP_INVOKE), LABEL(OP_CLOSURE), LABEL(OP_RETURN),
            LABEL(OP_LIST), LABEL(OP_MAP), LABEL(OP_GET_INDEX), LABEL(OP_SET_INDEX),
            LABEL(OP_GET_FIELD), LABEL(OP_SET_FIELD), LABEL(OP_FORMAT),
            LABEL(OP_STRUCT), LABEL(OP_METHOD), LABEL(OP_FIELDS_INIT), LABEL(OP_NEW),
            LABEL(OP_TYPE_CALL), LABEL(OP_ENUM),
            LABEL(OP_ITER_PREP), LABEL(OP_ITER_NEXT), LABEL(OP_MATCH_FAIL),
            LABEL(OP_IMPORT), LABEL(OP_IMPORT_NAME), LABEL(OP_IMPORT_VALUE), LABEL(OP_IMPORT_ALL), LABEL(OP_IMPORT_NATIVE),
            LABEL(OP_EXPORT),
            LABEL(OP_SET_LOCAL_POP), LABEL(OP_ADD_LOCAL), LABEL(OP_GET_SELF_FIELD), LABEL(OP_SET_SELF_FIELD),
            LABEL(OP_TRY), LABEL(OP_END_TRY), LABEL(OP_THROW), LABEL(OP_AWAIT), LABEL(OP_RETURN_ASYNC),
            LABEL(OP_NAMESPACE),
            LABEL(OP_GET_LOCAL_OWN), LABEL(OP_GET_GLOBAL_OWN), LABEL(OP_APPEND),
            LABEL(OP_GET_LOCAL2), LABEL(OP_GET_LOCAL_CONSTANT), LABEL(OP_SET_GLOBAL_POP),
            LABEL(OP_LESS_LOCALS_JUMP), LABEL(OP_LESS_LOCAL_CONSTANT_JUMP), LABEL(OP_LESS_JUMP), LABEL(OP_LESS_EQUAL_JUMP), LABEL(OP_GREATER_JUMP),
            LABEL(OP_GREATER_EQUAL_JUMP), LABEL(OP_EQUAL_JUMP), LABEL(OP_NOT_EQUAL_JUMP),
        };
        #define CASE(op) L_##op
        #define NEXT() goto *labels[READ_BYTE()]
    #else
        #define CASE(op) case op
        #define NEXT() goto next
    #endif

    LOAD_FRAME();

#ifdef USE_COMPUTED_GOTO
    NEXT();
    {
#else
    next:
    switch(READ_BYTE()){
#endif

    // ======== valeurs ========

    CASE(OP_CONSTANT): PUSH(READ_CONSTANT()); NEXT();
    CASE(OP_NONE): PUSH(NONE_VAL); NEXT();
    CASE(OP_TRUE): PUSH(BOOL_VAL(true)); NEXT();
    CASE(OP_FALSE): PUSH(BOOL_VAL(false)); NEXT();
    CASE(OP_POP): vm->stack_top--; NEXT();
    CASE(OP_DUP): PUSH(PEEK(0)); NEXT();
    CASE(OP_DUP2): PUSH(PEEK(1)); PUSH(PEEK(1)); NEXT();

    // ======== variables ========

    CASE(OP_GET_LOCAL):{
        Value value = slots[READ_BYTE()];
        value_share(value);
        PUSH(value);
        NEXT();
    }
    CASE(OP_SET_LOCAL): slots[READ_BYTE()] = PEEK(0); NEXT();
    CASE(OP_GET_UPVALUE):{
        Value value = *frame->closure->upvalues[READ_BYTE()]->location;
        value_share(value);
        PUSH(value);
        NEXT();
    }
    CASE(OP_SET_UPVALUE): *frame->closure->upvalues[READ_BYTE()]->location = PEEK(0); NEXT();

    CASE(OP_GET_GLOBAL):{
        int index = READ_SHORT();
        Value value = module->globals.values[index];
        if(IS_UNDEFINED(value)){
            SYNC();
            value = undefined_global(vm,module,index);
        }
        value_share(value);
        PUSH(value);
        NEXT();
    }
    CASE(OP_SET_GLOBAL):{
        int index = READ_SHORT();
        SYNC();
        set_global(vm,module,index,PEEK(0));
        NEXT();
    }
    CASE(OP_DEFINE_GLOBAL):{
        int index = READ_SHORT();
        module->globals.values[index] = POP();
        NEXT();
    }
    CASE(OP_GET_BUILTIN):{
        ObjString *name = READ_STRING();
        Value value;
        if(!table_get(&vm->builtins,name,&value)){
            SYNC();
            vm_error(vm,"`%s` n'est pas définie",name->chars);
        }
        PUSH(value);
        NEXT();
    }
    CASE(OP_CLOSE_UPVALUE):
        close_upvalues(vm,vm->stack_top - 1);
        vm->stack_top--;
        NEXT();

    // ======== vérifications de type ========

    CASE(OP_CHECK_TYPE):{
        TypeCheck *check = &frame->closure->function->chunk.checks[READ_SHORT()];
        SYNC();
        check_type(vm,module,check,PEEK(0));
        NEXT();
    }

    // ======== opérateurs ========

    CASE(OP_ADD): BINARY(OP_ADD,NUMBER_VAL(NUM_A + NUM_B)); NEXT();
    CASE(OP_SUBTRACT): BINARY(OP_SUBTRACT,NUMBER_VAL(NUM_A - NUM_B)); NEXT();
    CASE(OP_MULTIPLY): BINARY(OP_MULTIPLY,NUMBER_VAL(NUM_A * NUM_B)); NEXT();
    CASE(OP_LESS): BINARY(OP_LESS,BOOL_VAL(NUM_A < NUM_B)); NEXT();
    CASE(OP_LESS_EQUAL): BINARY(OP_LESS_EQUAL,BOOL_VAL(NUM_A <= NUM_B)); NEXT();
    CASE(OP_GREATER): BINARY(OP_GREATER,BOOL_VAL(NUM_A > NUM_B)); NEXT();
    CASE(OP_GREATER_EQUAL): BINARY(OP_GREATER_EQUAL,BOOL_VAL(NUM_A >= NUM_B)); NEXT();

    // Une division par zéro passe par vm_binary, qui affiche l'erreur.
    CASE(OP_DIVIDE):
        if(IS_NUMBER(PEEK(0)) && AS_NUMBER(PEEK(0)) == 0)
            goto divide_slow;
        BINARY(OP_DIVIDE,NUMBER_VAL(NUM_A / NUM_B));
        NEXT();
    divide_slow:{
        SYNC();
        Value r = vm_binary(vm,OP_DIVIDE,PEEK(1),PEEK(0));
        vm->stack_top -= 1;
        vm->stack_top[-1] = r;
        NEXT();
    }
    CASE(OP_MODULO):
        if(IS_NUMBER(PEEK(0)) && AS_NUMBER(PEEK(0)) == 0)
            goto modulo_slow;
        BINARY(OP_MODULO,NUMBER_VAL(modulo(NUM_A,NUM_B)));
        NEXT();
    modulo_slow:{
        SYNC();
        Value r = vm_binary(vm,OP_MODULO,PEEK(1),PEEK(0));
        vm->stack_top -= 1;
        vm->stack_top[-1] = r;
        NEXT();
    }

    CASE(OP_EQUAL):{
        Value b = POP(), a = PEEK(0);
        bool equal = IS_NUMBER(a) && IS_NUMBER(b) ? NUM_A == NUM_B : value_equals(a,b);
        vm->stack_top[-1] = BOOL_VAL(equal);
        NEXT();
    }
    CASE(OP_NOT_EQUAL):{
        Value b = POP(), a = PEEK(0);
        bool equal = IS_NUMBER(a) && IS_NUMBER(b) ? NUM_A == NUM_B : value_equals(a,b);
        vm->stack_top[-1] = BOOL_VAL(!equal);
        NEXT();
    }
    CASE(OP_NEGATE):{
        Value value = PEEK(0);
        if(IS_NUMBER(value)){
            vm->stack_top[-1] = NUMBER_VAL(-AS_NUMBER(value));
        }else{
            SYNC();
            vm->stack_top[-1] = negate(vm,value);
        }
        NEXT();
    }
    CASE(OP_NOT): vm->stack_top[-1] = BOOL_VAL(!value_is_true(PEEK(0))); NEXT();
    CASE(OP_TO_BOOL): vm->stack_top[-1] = BOOL_VAL(value_is_true(PEEK(0))); NEXT();

    // ======== sauts ========

    CASE(OP_JUMP):{
        int distance = READ_SHORT();
        ip += distance;
        NEXT();
    }
    CASE(OP_JUMP_IF_FALSE):{
        int distance = READ_SHORT();
        Value condition = POP();
        bool truth = IS_BOOL(condition) ? AS_BOOL(condition) : value_is_true(condition);
        if(!truth)
            ip += distance;
        NEXT();
    }
    CASE(OP_LOOP):{
        int distance = READ_SHORT();
        ip -= distance;
        SYNC();
        SAFEPOINT();
        NEXT();
    }

    // ======== fonctions ========

    CASE(OP_CALL):{
        int argc = READ_BYTE();
        Value callee = PEEK(argc);
        SYNC();
        // Une closure est le cas fréquent : sans passer par call_value.
        if(IS_CLOSURE(callee)){
            call_closure(vm,AS_CLOSURE(callee),argc);
            CALLED(true);
        }else{
            CALLED(call_value(vm,callee,argc));
        }
        NEXT();
    }
    CASE(OP_INVOKE):{
        ObjString *name = READ_STRING();
        int argc = READ_BYTE();
        InvokeCache *cache = &frame->closure->function->chunk.caches[READ_SHORT()];
        Value receiver = vm->stack_top[-argc - 1];
        SYNC();
        if(IS_OBJ(receiver) && (int)OBJ_TYPE(receiver) == cache->type){
            if(cache->native != NULL){
                Value result = cache->native(vm,receiver,argc,vm->stack_top - argc);
                vm->stack_top -= argc + 1;
                PUSH(result);
                NEXT();
            }
            ObjInstance *instance = AS_INSTANCE(receiver);
            if(instance->structure == cache->structure && cache->epoch == vm->method_epoch){
                Value callee = cache->field >= 0 ? instance->fields[cache->field] : cache->method;
                if(cache->field >= 0)
                    vm->stack_top[-argc - 1] = callee;
                CALLED(call_value(vm,callee,argc));
                NEXT();
            }
        }
        ast_t *name_node = frame->closure->function->chunk.nodes[ip - 5 - frame->closure->function->chunk.code];
        CALLED(invoke(vm,name,argc,name_node,cache));
        NEXT();
    }
    CASE(OP_CLOSURE):{
        ObjFunction *function = AS_FUNCTION(READ_CONSTANT());
        ObjClosure *closure = closure_new(vm,function);
        PUSH(OBJ_VAL(closure));
        for(int i = 0; i < closure->upvalue_count; i++){
            int is_local = READ_BYTE();
            int index = READ_BYTE();
            closure->upvalues[i] = is_local ? capture_upvalue(vm,slots + index) : frame->closure->upvalues[index];
        }
        NEXT();
    }
    CASE(OP_RETURN):{
        Value result = POP();
        close_upvalues(vm,slots);
        vm->frame_count--;
        vm->stack_top = slots;
        if(vm->frame_count == base)
            return result;
        PUSH(result);
        LOAD_FRAME();
        SAFEPOINT();
        NEXT();
    }

    // ======== list, map, accès ========

    CASE(OP_LIST):{
        int count = READ_SHORT();
        Value list = make_list(vm,count);
        PUSH(list);
        NEXT();
    }
    CASE(OP_MAP):{
        int count = READ_SHORT();
        SYNC();
        Value map = make_map(vm,count);
        PUSH(map);
        NEXT();
    }
    CASE(OP_GET_INDEX):{
        Value index = PEEK(0), container = PEEK(1);
        Value value;
        if(IS_LIST(container) && IS_NUMBER(index) && AS_NUMBER(index) >= 0 &&
           AS_NUMBER(index) < AS_LIST(container)->count && AS_NUMBER(index) == (int)AS_NUMBER(index)){
            value = AS_LIST(container)->items[(int)AS_NUMBER(index)];
        }else{
            SYNC();
            value = get_index_slow(vm,container,index);
        }
        vm->stack_top -= 1;
        vm->stack_top[-1] = value;
        NEXT();
    }
    CASE(OP_SET_INDEX):{
        int distance = READ_SHORT();
        Value value = POP(), index = POP(), container = POP();
        SYNC();
        if(set_index(vm,container,index,value))
            ip += distance;
        NEXT();
    }
    CASE(OP_GET_FIELD):{
        ObjString *name = READ_STRING();
        Value object = PEEK(0);
        if(IS_INSTANCE(object)){
            int index = struct_field_index(AS_INSTANCE(object)->structure,name);
            if(index >= 0){
                vm->stack_top[-1] = AS_INSTANCE(object)->fields[index];
                NEXT();
            }
        }
        SYNC();
        vm->stack_top[-1] = get_field_slow(vm,object,name);
        NEXT();
    }
    CASE(OP_SET_FIELD):{
        ObjString *name = READ_STRING();
        Value value = POP();
        Value object = PEEK(0);
        SYNC();
        int index = IS_INSTANCE(object) ? struct_field_index(AS_INSTANCE(object)->structure,name) : -1;
        if(index >= 0){
            ObjInstance *instance = AS_INSTANCE(object);
            if(instance->structure->field_is_const[index] || instance->structure->field_types[index].kind != TYPE_ANY)
                check_field(vm,module,instance,index,value);
            instance->fields[index] = value;
        }else{
            set_field_slow(vm,object,name,value);
        }
        vm->stack_top[-1] = value;
        NEXT();
    }
    CASE(OP_FORMAT):{
        int count = READ_BYTE();
        SYNC();
        Value text = format(vm,count);
        PUSH(text);
        NEXT();
    }

    // ======== structures et énumérations ========

    CASE(OP_STRUCT): PUSH(new_struct(vm,AS_STRUCT(READ_CONSTANT()))); NEXT();
    CASE(OP_ENUM): PUSH(new_enum(vm,AS_ENUM(READ_CONSTANT()))); NEXT();
    CASE(OP_METHOD):{
        ObjString *name = READ_STRING();
        Value method = POP();
        define_method(vm,AS_STRUCT(PEEK(0)),name,method);
        NEXT();
    }
    CASE(OP_FIELDS_INIT):{
        Value closure = POP();
        AS_STRUCT(PEEK(0))->fields_init = closure;
        NEXT();
    }
    CASE(OP_NEW):{
        ObjString *name = READ_STRING();
        int argc = READ_BYTE();
        SYNC();
        ObjStruct *structure = find_struct(vm,module,PEEK(argc),name);
        Value object = structure != NULL ? vm_new_instance(vm,structure,argc,vm->stack_top - argc) :
            async_promise_construct(vm,argc,vm->stack_top - argc);
        vm->stack_top -= argc + 1;
        PUSH(object);
        NEXT();
    }
    CASE(OP_TYPE_CALL):{
        ObjString *name = READ_STRING();
        int argc = READ_BYTE();
        SYNC();
        Value result = typer_type_call(vm,module,name,argc,vm->stack_top - argc);
        vm->stack_top -= argc;
        PUSH(result);
        NEXT();
    }

    // ======== for ... in et match ========

    CASE(OP_ITER_PREP):{
        SYNC();
        Value keys = iter_prep(vm,PEEK(0));
        PUSH(keys);
        PUSH(NUMBER_VAL(0));
        NEXT();
    }
    CASE(OP_ITER_NEXT):{
        int count = READ_BYTE();
        int distance = READ_SHORT();
        if(!iter_next(vm,count))
            ip += distance;
        NEXT();
    }
    CASE(OP_MATCH_FAIL):{
        int has_enum = READ_BYTE();
        Value subject = PEEK(0);
        if(has_enum || IS_ENUM_VALUE(subject)){
            SYNC();
            vm_error(vm,"ce match ne traite pas %s",vm_to_string(vm,subject)->chars);
        }
        vm->stack_top--;
        NEXT();
    }

    // ======== modules ========

    CASE(OP_IMPORT):{
        ObjString *path = READ_STRING();
        SYNC();
        Value module = module_import(vm,path);
        PUSH(module);
        NEXT();
    }
    CASE(OP_IMPORT_NAME):{
        ObjString *name = READ_STRING();
        SYNC();
        module_import_name(vm,module,AS_MODULE(PEEK(0)),name);
        NEXT();
    }
    CASE(OP_IMPORT_VALUE):{
        ObjString *name = READ_STRING();
        SYNC();
        vm->stack_top[-1] = module_import_value(vm,AS_MODULE(PEEK(0)),name);
        NEXT();
    }
    CASE(OP_IMPORT_ALL):
        module_import_all(vm,module,AS_MODULE(PEEK(0)));
        vm->stack_top--;
        NEXT();
    CASE(OP_IMPORT_NATIVE):{
        ObjString *path = READ_STRING();
        ObjString *name = READ_STRING();
        // L'erreur « impossible d'ouvrir » se situe sur l'import, pas sur le nom.
        frame->ip = ip - 2;
        Value native = natives_load_library(vm,path->chars,name);
        PUSH(native);
        NEXT();
    }
    CASE(OP_EXPORT):{
        ObjString *name = READ_STRING();
        SYNC();
        module_export(vm,module,name);
        NEXT();
    }

    // ======== instructions rapides ========

    CASE(OP_SET_LOCAL_POP): slots[READ_BYTE()] = POP(); NEXT();
    CASE(OP_ADD_LOCAL):{
        Value *local = &slots[READ_BYTE()];
        Value step = READ_CONSTANT();
        if(IS_NUMBER(*local) && IS_NUMBER(step)){
            *local = NUMBER_VAL(AS_NUMBER(*local) + AS_NUMBER(step));
        }else{
            SYNC();
            *local = append(vm,*local,step);
        }
        NEXT();
    }
    CASE(OP_GET_LOCAL_OWN): PUSH(slots[READ_BYTE()]); NEXT();
    CASE(OP_GET_GLOBAL_OWN):{
        int index = READ_SHORT();
        Value value = module->globals.values[index];
        if(IS_UNDEFINED(value)){
            SYNC();
            value = undefined_global(vm,module,index);
            value_share(value);
        }
        PUSH(value);
        NEXT();
    }
    // ======== superinstructions ========

    CASE(OP_GET_LOCAL2):{
        Value a = slots[READ_BYTE()];
        Value b = slots[READ_BYTE()];
        value_share(a);
        value_share(b);
        vm->stack_top[0] = a;
        vm->stack_top[1] = b;
        vm->stack_top += 2;
        NEXT();
    }
    CASE(OP_GET_LOCAL_CONSTANT):{
        Value a = slots[READ_BYTE()];
        value_share(a);
        vm->stack_top[0] = a;
        vm->stack_top[1] = READ_CONSTANT();
        vm->stack_top += 2;
        NEXT();
    }
    CASE(OP_SET_GLOBAL_POP):{
        int index = READ_SHORT();
        SYNC();
        set_global(vm,module,index,PEEK(0));
        vm->stack_top--;
        NEXT();
    }

    // La comparaison, puis le saut si elle est fausse. Le cas lent garde a et b
    // sur la pile pendant vm_binary (un __str__ peut tourner).
    #define COMPARE_JUMP(op,test) do{                                   \
        int distance = READ_SHORT();                                    \
        Value b = PEEK(0), a = PEEK(1);                                 \
        bool truth;                                                     \
        if(IS_NUMBER(a) && IS_NUMBER(b)){                               \
            truth = (test);                                             \
        }else{                                                          \
            SYNC();                                                     \
            Value r = vm_binary(vm,op,a,b);                             \
            truth = IS_BOOL(r) ? AS_BOOL(r) : value_is_true(r);         \
        }                                                               \
        vm->stack_top -= 2;                                             \
        if(!truth)                                                      \
            ip += distance;                                             \
    }while(0)

    // `i < n` et `i < 100` sans passer par la pile.
    #define LESS_JUMP_WITH(get_b) do{                                   \
        Value a = slots[READ_BYTE()];                                   \
        Value b = get_b;                                                \
        int distance = READ_SHORT();                                    \
        bool truth;                                                     \
        if(IS_NUMBER(a) && IS_NUMBER(b)){                               \
            truth = AS_NUMBER(a) < AS_NUMBER(b);                        \
        }else{                                                          \
            SYNC();                                                     \
            Value r = vm_binary(vm,OP_LESS,a,b);                        \
            truth = IS_BOOL(r) ? AS_BOOL(r) : value_is_true(r);         \
        }                                                               \
        if(!truth)                                                      \
            ip += distance;                                             \
    }while(0)
    CASE(OP_LESS_LOCALS_JUMP): LESS_JUMP_WITH(slots[READ_BYTE()]); NEXT();
    CASE(OP_LESS_LOCAL_CONSTANT_JUMP): LESS_JUMP_WITH(READ_CONSTANT()); NEXT();
    CASE(OP_LESS_JUMP): COMPARE_JUMP(OP_LESS,NUM_A < NUM_B); NEXT();
    CASE(OP_LESS_EQUAL_JUMP): COMPARE_JUMP(OP_LESS_EQUAL,NUM_A <= NUM_B); NEXT();
    CASE(OP_GREATER_JUMP): COMPARE_JUMP(OP_GREATER,NUM_A > NUM_B); NEXT();
    CASE(OP_GREATER_EQUAL_JUMP): COMPARE_JUMP(OP_GREATER_EQUAL,NUM_A >= NUM_B); NEXT();
    CASE(OP_EQUAL_JUMP):
    CASE(OP_NOT_EQUAL_JUMP):{
        bool want_equal = ip[-1] == OP_EQUAL_JUMP;
        int distance = READ_SHORT();
        Value b = PEEK(0), a = PEEK(1);
        bool equal = IS_NUMBER(a) && IS_NUMBER(b) ? NUM_A == NUM_B : value_equals(a,b);
        vm->stack_top -= 2;
        if(equal != want_equal)
            ip += distance;
        NEXT();
    }

    CASE(OP_APPEND):{
        Value b = PEEK(0), a = PEEK(1);
        Value r;
        if(IS_NUMBER(a) && IS_NUMBER(b)){
            r = NUMBER_VAL(AS_NUMBER(a) + AS_NUMBER(b));
        }else{
            SYNC();
            r = append(vm,a,b);
        }
        vm->stack_top -= 1;
        vm->stack_top[-1] = r;
        NEXT();
    }
    CASE(OP_GET_SELF_FIELD): PUSH(AS_INSTANCE(slots[0])->fields[READ_BYTE()]); NEXT();
    CASE(OP_SET_SELF_FIELD): AS_INSTANCE(slots[0])->fields[READ_BYTE()] = POP(); NEXT();

    // ======== exceptions et asynchrone ========

    CASE(OP_TRY):{
        int distance = READ_SHORT();
        handler_push(vm,HANDLER_TRY)->catch_ip = ip + distance;
        NEXT();
    }
    CASE(OP_END_TRY): vm->handler_count--; NEXT();
    CASE(OP_THROW):{
        SYNC();
        vm_throw(vm,POP());
    }
    CASE(OP_AWAIT):{
        SYNC();
        Fiber *fiber = vm->fiber;
        // La fibre a démarré dans ce vm_run : elle peut quitter la pile.
        if(fiber != NULL && vm->handlers[fiber->handler].run_depth == vm->run_depth){
            ObjPromise *awaited = promise_resolved(vm,PEEK(0));
            vm->stack_top[-1] = OBJ_VAL(awaited);
            promise_wake_fiber(vm,awaited,fiber);
            vm->stack_top--;
            ObjPromise *promise = fiber->promise;
            fiber_suspend(vm,fiber);
            if(vm->frame_count == base)
                return OBJ_VAL(promise);
            PUSH(OBJ_VAL(promise));
            LOAD_FRAME();
            NEXT();
        }
        Value result = async_await_here(vm,PEEK(0));
        vm->stack_top[-1] = result;
        NEXT();
    }
    CASE(OP_RETURN_ASYNC):{
        Value result = POP();
        close_upvalues(vm,slots);
        vm->frame_count--;
        vm->stack_top = slots;
        Fiber *fiber = vm->fiber;
        ObjPromise *promise = fiber->promise;
        PUSH(OBJ_VAL(promise));     // gardée en vie
        PUSH(result);
        fiber_finish(vm,fiber);
        promise_resolve(vm,promise,result);
        vm->stack_top--;
        if(vm->frame_count == base)
            return POP();
        LOAD_FRAME();
        SAFEPOINT();
        NEXT();
    }
    CASE(OP_NAMESPACE):{
        SYNC();
        vm->stack_top[-1] = module_namespace(vm,AS_MODULE(PEEK(0)));
        NEXT();
    }

#ifdef USE_COMPUTED_GOTO
    }
#else
    default:
        SYNC();
        vm_error(vm,"instruction inconnue %d",ip[-1]);
    }
#endif

    #undef LOAD_FRAME
    #undef SYNC
    #undef READ_BYTE
    #undef READ_SHORT
    #undef READ_CONSTANT
    #undef READ_STRING
    #undef PUSH
    #undef POP
    #undef PEEK
    #undef CALLED
    #undef BINARY
    #undef CASE
    #undef NEXT
}


/*
    vm_run pose le point de reprise de sa profondeur (vm->run_depth, déjà
    comptée par l'appelant), puis exécute. Une erreur qui arrive à un bloc try
    ou au début d'une fibre de cette profondeur revient ici par siglongjmp :
    la pile a déjà été remise à la bonne hauteur par vm_throw.
*/
static Value vm_run(VM *vm, int base, Value callee, int call_argc, bool throw_first, Value thrown){
    sigjmp_buf jump;
    int depth = vm->run_depth;
    if(depth >= vm->run_capacity){
        vm->run_capacity = depth < 16 ? 32 : depth * 2;
        vm->run_jumps = ceflo_realloc(vm->run_jumps,sizeof(sigjmp_buf*) * (size_t)vm->run_capacity);
    }
    vm->run_jumps[depth] = &jump;

    if(sigsetjmp(jump,0) != 0){
        vm->run_jumps[depth] = &jump;
        Handler *handler = &vm->handlers[vm->handler_count - 1];
        Value error = vm->thrown;
        vm->thrown = NONE_VAL;

        if(handler->kind == HANDLER_TRY){
            uint8_t *catch_ip = handler->catch_ip;
            unwind(vm,handler);
            vm->handler_count--;
            vm->frames[vm->frame_count - 1].ip = catch_ip;
            vm_push(vm,error);
        }else{
            // HANDLER_FIBER : la fibre s'arrête et sa promesse est rejetée.
            Fiber *fiber = handler->fiber;
            ObjPromise *promise = fiber->promise;
            unwind(vm,handler);
            fiber_finish(vm,fiber);
            vm_push(vm,OBJ_VAL(promise));
            promise_reject(vm,promise,error);
            if(vm->frame_count == base)
                return vm_pop(vm);
        }
    }else if(throw_first){
        vm_throw(vm,thrown);
    }else if(call_argc >= 0 && !call_value(vm,callee,call_argc)){
        return vm_pop(vm);     // une native : le résultat est déjà là
    }
    return vm_execute(vm,base);
}


//                          ===================================== $VM ==============================================


void vm_init(VM *vm, int argc, char **argv){
    // Réservés une fois : le système ne donne les pages qu'à l'usage.
    vm->frames = ceflo_alloc(sizeof(CallFrame) * FRAMES_MAX);
    vm->frame_count = 0;
    vm->stack = ceflo_alloc(sizeof(Value) * STACK_MAX);
    vm->stack_top = vm->stack;
    vm->open_upvalues = NULL;

    vm->objects = NULL;
    vm->bytes_allocated = 0;
    vm->next_gc = 1024 * 1024;
    vm->gray_stack = NULL;
    vm->gray_count = 0;
    vm->gray_capacity = 0;
    vm->root_count = 0;
    vm->handlers = NULL;
    vm->handler_count = vm->handler_capacity = 0;
    vm->run_jumps = NULL;
    vm->run_depth = vm->run_capacity = 0;
    vm->thrown = NONE_VAL;
    vm->holds = NULL;
    vm->hold_count = vm->hold_capacity = 0;
    vm->fiber = NULL;
    vm->fibers = NULL;
    vm->fiber_depth = 0;
    vm->promise_global = NONE_VAL;
    vm->name_init = vm->name_str = vm->name_cast = vm->name_main = NULL;
    vm->disassemble = false;

    table_init(&vm->strings);
    memset(vm->string_cache,0,sizeof(vm->string_cache));
    table_init(&vm->builtins);
    table_init(&vm->modules);
    table_init(&vm->native_modules);

    vm->name_init = string_from(vm,"__init__");
    vm->name_str = string_from(vm,"__str__");
    vm->name_cast = string_from(vm,"__cast__");
    vm->name_main = string_from(vm,"main");

    natives_define_core(vm,argc,argv);
    async_define(vm);
}

void vm_free(VM *vm){
    // natives_free après les objets : il ferme les bibliothèques et libère les noms des natives.
    vm_free_fibers(vm);
    async_free(vm);
    gc_free_objects(vm);
    natives_free(vm);
    free(vm->handlers);
    free(vm->run_jumps);
    free(vm->holds);
    table_free(&vm->builtins);
    table_free(&vm->modules);
    table_free(&vm->native_modules);
    table_free(&vm->strings);
    free(vm->stack);
    free(vm->frames);
    vm->stack = vm->stack_top = NULL;
    vm->frames = NULL;
}

void vm_mark_fibers(VM *vm){
    for(Fiber *fiber = vm->fibers; fiber != NULL; fiber = fiber->next_all){
        gc_mark_object(vm,(Obj*)fiber->promise);
        for(int i = 0; i < fiber->frame_count; i++)
            gc_mark_object(vm,(Obj*)fiber->frames[i].closure);
        for(int i = 0; i < fiber->value_count; i++)
            gc_mark_value(vm,fiber->values[i]);
        for(ObjUpvalue *upvalue = fiber->upvalues; upvalue != NULL; upvalue = upvalue->next)
            gc_mark_object(vm,(Obj*)upvalue);
    }
}

void vm_free_fibers(VM *vm){
    while(vm->fibers != NULL)
        fiber_destroy(vm,vm->fibers);
}

void vm_protect(VM *vm, Value *value){
    if(vm->root_count == (int)(sizeof(vm->roots) / sizeof(vm->roots[0])))
        vm_error(vm,TOO_DEEP);
    vm->roots[vm->root_count++] = value;
}

void vm_unprotect(VM *vm, int count){
    vm->root_count -= count;
}

void vm_define_builtin(VM *vm, const char *name, NativeFn function){
    ObjString *key = string_from(vm,name);
    table_set(&vm->builtins,key,OBJ_VAL(native_new(vm,name,function)));
}

void vm_define_builtin_value(VM *vm, const char *name, Value value){
    table_set(&vm->builtins,string_from(vm,name),value);
}
