/**
 * @file async.c
 * @brief fibres, promesses, minuteries et boucle d'événements
 *
 * [NOTE]
 *      Une fibre est une pile C allouée à part (mmap), où l'on entre et d'où l'on
 *      sort avec swapcontext. Le visitor étant récursif, toute l'exécution d'une
 *      fonction `async` vit sur cette pile : un `await` peut donc la suspendre au
 *      milieu de n'importe quelle expression, sans rien transformer dans l'AST.
 *
 *      Chaque fibre a son propre visitor, sa pile de temporaires pour le garbage
 *      collector, ses cadres `try` et ses limites de pile : fiber_resume échange
 *      tout cela à l'entrée et à la sortie.
 *
 *      Une promesse réglée ne réveille personne directement : elle range ses
 *      réactions dans la file des microtâches. La boucle les exécute, puis attend
 *      les minuteries et les descripteurs (poll) quand la file est vide.
 *
 *      Une promesse rejetée que personne n'écoute, une fois la file vidée, est une
 *      erreur fatale, comme une erreur qui n'est pas rattrapée.
 */

/* macOS : les routines ucontext (obsolètes) ne sont déclarées qu’avec _XOPEN_SOURCE ;
 * _DARWIN_C_SOURCE garde le reste de l’API système visible. */
#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include <unistd.h>
#include <ucontext.h>
#include <sys/mman.h>

#include "include/async.h"
#include "include/error.h"

#if defined(__SANITIZE_ADDRESS__)
    #define CEFLO_ASAN 1
#elif defined(__has_feature)
    #if __has_feature(address_sanitizer)
        #define CEFLO_ASAN 1
    #endif
#endif

#ifdef CEFLO_ASAN
    #include <sanitizer/common_interface_defs.h>
#endif

#if defined(__has_include)
    #if __has_include(<valgrind/valgrind.h>)
        #include <valgrind/valgrind.h>
        #define CEFLO_VALGRIND 1
    #endif
#endif

#define FIBER_STACK_SIZE (16UL * 1024 * 1024)   // de la mémoire virtuelle : seules les pages touchées comptent
#define FIBER_POOL_MAX 64
#define FIBER_MAX_DEPTH 1000      // des fonctions async qui s'appellent sans jamais attendre


//                          ===================================== $FIBRES ==============================================


typedef enum{
    FIBER_CALL,       // appelle une fonction et règle `promise` avec son résultat
    FIBER_ASYNC,      // le corps d'une fonction async
    FIBER_FINALLY,    // promesse.finally(f) : appelle f puis reprend le règlement de `original`
    FIBER_JOB,        // une tâche écrite en C
}fiber_kind;

typedef struct FIBER{
    ucontext_t context;
    ucontext_t caller;
    char *stack;
    gc_temps_t *temps;
    try_frame_t *try_current;
    visitor_t visitor;

    fiber_kind kind;
    value_t *function;
    value_t **args;
    int argc;
    ast_t *node;
    value_t *promise;
    value_t *original;
    async_job_t job;
    void *data;

    bool done;
    struct FIBER *previous;
    struct FIBER *next;

    #ifdef CEFLO_ASAN
        void *fake_stack;
        const void *caller_bottom;
        size_t caller_size;
    #endif
    #ifdef CEFLO_VALGRIND
        unsigned valgrind_id;
    #endif
}fiber_t;

static fiber_t *fibers;               // toutes les fibres vivantes, pour le garbage collector
static fiber_t *fiber_current;        // NULL : le programme principal
static char *stack_pool[FIBER_POOL_MAX];
static int stack_pool_size;
static size_t page_size;
static int fiber_depth;              // les fibres imbriquées en ce moment, l'une démarrée par l'autre
static scope_t *async_builtins;
static visitor_t async_visitor;       // pour afficher une erreur hors d'une fibre

static char *fiber_stack_alloc(void){
    if(stack_pool_size > 0)
        return stack_pool[--stack_pool_size];

    if(page_size == 0)
        page_size = (size_t)sysconf(_SC_PAGESIZE);

    char *stack = mmap(NULL,FIBER_STACK_SIZE,PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,-1,0);
    if(stack == MAP_FAILED)
        visitor_error(NULL,"mémoire insuffisante : trop de fonctions async en attente");
    // La page du bas est interdite : un débordement donne un segfault franc, jamais une corruption.
    mprotect(stack,page_size,PROT_NONE);
    return stack;
}

static void fiber_stack_release(char *stack){
    if(stack_pool_size < FIBER_POOL_MAX)
        stack_pool[stack_pool_size++] = stack;
    else
        munmap(stack,FIBER_STACK_SIZE);
}

static void fiber_run(fiber_t *fiber);

static void fiber_entry(void){
    fiber_t *fiber = fiber_current;

    #ifdef CEFLO_ASAN
        __sanitizer_finish_switch_fiber(NULL,&fiber->caller_bottom,&fiber->caller_size);
    #endif

    fiber_run(fiber);
    fiber->done = true;

    #ifdef CEFLO_ASAN
        __sanitizer_start_switch_fiber(NULL,fiber->caller_bottom,fiber->caller_size);
    #endif
    setcontext(&fiber->caller);
}

static fiber_t *fiber_new(fiber_kind kind){
    if(fiber_depth >= FIBER_MAX_DEPTH)
        visitor_error(NULL,"trop d'appels async imbriqués : la récursion ne s'arrête peut-être jamais");

    char *stack = fiber_stack_alloc();
    fiber_t *fiber = ceflo_alloc(sizeof(*fiber));
    fiber->kind = kind;
    fiber->stack = stack;
    fiber->temps = gc_temps_new();
    fiber->visitor.builtins = async_builtins;
    fiber->visitor.scope = async_builtins;

    getcontext(&fiber->context);
    fiber->context.uc_stack.ss_sp = fiber->stack + page_size;
    fiber->context.uc_stack.ss_size = FIBER_STACK_SIZE - page_size;
    fiber->context.uc_link = NULL;
    makecontext(&fiber->context,fiber_entry,0);

    #ifdef CEFLO_VALGRIND
        fiber->valgrind_id = VALGRIND_STACK_REGISTER(fiber->stack + page_size,fiber->stack + FIBER_STACK_SIZE);
    #endif

    fiber->next = fibers;
    if(fibers != NULL)
        fibers->previous = fiber;
    fibers = fiber;
    return fiber;
}

static void fiber_destroy(fiber_t *fiber){
    if(fiber->previous != NULL)
        fiber->previous->next = fiber->next;
    else
        fibers = fiber->next;
    if(fiber->next != NULL)
        fiber->next->previous = fiber->previous;

    #ifdef CEFLO_VALGRIND
        VALGRIND_STACK_DEREGISTER(fiber->valgrind_id);
    #endif

    gc_temps_free(fiber->temps);
    fiber_stack_release(fiber->stack);
    free(fiber->args);
    free(fiber);
}

/**
 * @brief entre dans la fibre jusqu'à son prochain await ou sa fin.
 *        Le contexte de l'appelant (temporaires, cadres try, pile) est rendu au retour.
 */
static void fiber_resume(fiber_t *fiber){
    fiber_t *previous = fiber_current;
    gc_temps_t *temps = gc_temps_switch(fiber->temps);
    try_frame_t *try_current = error_try_current;
    char *stack_base;
    size_t stack_limit;
    ceflo_stack_get(&stack_base,&stack_limit);

    error_try_current = fiber->try_current;
    ceflo_stack_set(fiber->stack + FIBER_STACK_SIZE,FIBER_STACK_SIZE - page_size);
    fiber_current = fiber;
    fiber_depth += 1;

    #ifdef CEFLO_ASAN
        void *fake_stack = NULL;
        __sanitizer_start_switch_fiber(&fake_stack,fiber->stack + page_size,FIBER_STACK_SIZE - page_size);
    #endif

    swapcontext(&fiber->caller,&fiber->context);

    #ifdef CEFLO_ASAN
        __sanitizer_finish_switch_fiber(fake_stack,NULL,NULL);
    #endif

    fiber_current = previous;
    fiber_depth -= 1;
    fiber->try_current = error_try_current;
    error_try_current = try_current;
    gc_temps_switch(temps);
    ceflo_stack_set(stack_base,stack_limit);

    if(fiber->done)
        fiber_destroy(fiber);
}

// Rend la main à celui qui a repris la fibre. On revient ici au prochain fiber_resume.
static void fiber_yield(void){
    fiber_t *fiber = fiber_current;

    #ifdef CEFLO_ASAN
        __sanitizer_start_switch_fiber(&fiber->fake_stack,fiber->caller_bottom,fiber->caller_size);
    #endif

    swapcontext(&fiber->context,&fiber->caller);

    #ifdef CEFLO_ASAN
        __sanitizer_finish_switch_fiber(fiber->fake_stack,&fiber->caller_bottom,&fiber->caller_size);
    #endif
}

static void fiber_set_call(fiber_t *fiber, ast_t *node, value_t *function, value_t **args, int argc){
    fiber->node = node;
    fiber->function = function;
    fiber->argc = argc;
    fiber->args = ceflo_alloc(sizeof(value_t*) * (size_t)(argc > 0 ? argc : 1));
    for(int i = 0; i < argc; i++)
        fiber->args[i] = args[i];
}


//                          ===================================== $PROMESSES ==============================================


typedef enum{
    PROMISE_PENDING,
    PROMISE_FULFILLED,
    PROMISE_REJECTED,
}promise_state;

typedef enum{
    REACT_FIBER,      // réveille une fibre qui attend
    REACT_THEN,       // then(on_fulfilled, on_rejected)
    REACT_FINALLY,    // finally(on_fulfilled)
    REACT_ADOPT,      // une promesse résolue avec celle-ci suit son règlement
    REACT_NATIVE,     // Promise.all et ses cousines
}reaction_kind;

typedef void (*reaction_native_t)(value_t *state, int index, value_t *value, bool rejected);

typedef struct REACTION{
    reaction_kind kind;
    fiber_t *fiber;
    value_t *on_fulfilled;
    value_t *on_rejected;
    value_t *target;
    value_t *state;
    int index;
    reaction_native_t native;
    struct REACTION *next;
}reaction_t;

typedef struct{
    promise_state state;
    value_t *value;
    reaction_t *first;
    reaction_t *last;
    bool handled;     // quelqu'un écoute : un rejet n'est pas perdu
    bool locked;      // déjà résolue avec une autre promesse : les resolve suivants sont ignorés
}promise_t;

static void promise_trace(void *data){
    promise_t *promise = data;
    gc_mark_value(promise->value);
    for(reaction_t *reaction = promise->first; reaction != NULL; reaction = reaction->next){
        gc_mark_value(reaction->on_fulfilled);
        gc_mark_value(reaction->on_rejected);
        gc_mark_value(reaction->target);
        gc_mark_value(reaction->state);
    }
}

static void promise_destroy(void *data){
    promise_t *promise = data;
    reaction_t *reaction = promise->first;
    while(reaction != NULL){
        reaction_t *next = reaction->next;
        free(reaction);
        reaction = next;
    }
    free(promise);
}

static const char *promise_state_name(promise_t *promise){
    switch(promise->state){
        case PROMISE_PENDING: return "pending";
        case PROMISE_FULFILLED: return "fulfilled";
        default: return "rejected";
    }
}

static void promise_to_buffer(visitor_t *visitor, buffer_t *buffer, value_t *self){
    promise_t *promise = AS_NATIVE(self);
    Buffer_Append_Str(buffer,"<Promise ");
    Buffer_Append_Str(buffer,promise_state_name(promise));
    if(promise->state != PROMISE_PENDING){
        Buffer_Append_Str(buffer," : ");
        value_t *value = promise->value;
        if(promise->state == PROMISE_REJECTED && value->type == MAP && Value_map_get_name(value,"message") != NULL)
            value = Value_map_get_name(value,"message");
        Value_to_buffer(visitor,buffer,value);
    }
    Buffer_Append_Char(buffer,'>');
}

static value_t *promise_get(value_t *self, const char *name){
    if(strcmp(name,"state") == 0)
        return makeString(promise_state_name(AS_NATIVE(self)));
    return NULL;
}

static value_t *promise_method_then(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc);
static value_t *promise_method_catch(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc);
static value_t *promise_method_finally(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc);

static const native_method_t promise_methods[] = {
    {"then",&promise_method_then},
    {"catch",&promise_method_catch},
    {"finally",&promise_method_finally},
    {NULL,NULL},
};

const native_class_t promise_class = {
    .name = "Promise",
    .trace = promise_trace,
    .destroy = promise_destroy,
    .get = promise_get,
    .to_buffer = promise_to_buffer,
    .methods = promise_methods,
};

bool promise_is(value_t *value){
    return IS_NATIVE(value,&promise_class);
}

bool promise_is_pending(value_t *value){
    return ((promise_t*)AS_NATIVE(value))->state == PROMISE_PENDING;
}

value_t *promise_new(void){
    promise_t *promise = ceflo_alloc(sizeof(*promise));
    promise->value = makeNone();
    return makeNative(&promise_class,promise);
}


//                          ===================================== $MICROTACHES ==============================================


typedef struct{
    reaction_t *reaction;
    value_t *source;      // la promesse réglée
}job_t;

static job_t *jobs;
static size_t jobs_head;
static size_t jobs_size;
static size_t jobs_capacity;

static list_t *unhandled;          // les promesses rejetées sans personne pour les écouter

static void job_push(reaction_t *reaction, value_t *source){
    if(jobs_size == jobs_capacity){
        size_t capacity = jobs_capacity == 0 ? 64 : jobs_capacity * 2;
        job_t *grown = ceflo_alloc(capacity * sizeof(job_t));
        for(size_t i = 0; i < jobs_size; i++)
            grown[i] = jobs[(jobs_head + i) % jobs_capacity];
        free(jobs);
        jobs = grown;
        jobs_head = 0;
        jobs_capacity = capacity;
    }
    jobs[(jobs_head + jobs_size) % jobs_capacity] = (job_t){reaction,source};
    jobs_size += 1;
}

static bool job_pop(job_t *job){
    if(jobs_size == 0)
        return false;
    *job = jobs[jobs_head];
    jobs_head = (jobs_head + 1) % jobs_capacity;
    jobs_size -= 1;
    return true;
}

static void promise_add_reaction(value_t *promise_value, reaction_t *reaction){
    promise_t *promise = AS_NATIVE(promise_value);
    promise->handled = true;

    if(promise->state != PROMISE_PENDING){
        job_push(reaction,promise_value);
        return;
    }

    if(promise->last != NULL)
        promise->last->next = reaction;
    else
        promise->first = reaction;
    promise->last = reaction;
}

static reaction_t *reaction_new(reaction_kind kind){
    reaction_t *reaction = ceflo_alloc(sizeof(*reaction));
    reaction->kind = kind;
    return reaction;
}

static void promise_settle(value_t *promise_value, promise_state state, value_t *value){
    promise_t *promise = AS_NATIVE(promise_value);
    if(promise->state != PROMISE_PENDING)
        return;

    promise->state = state;
    promise->value = value;

    reaction_t *reaction = promise->first;
    promise->first = promise->last = NULL;
    while(reaction != NULL){
        reaction_t *next = reaction->next;
        reaction->next = NULL;
        job_push(reaction,promise_value);
        reaction = next;
    }

    if(state == PROMISE_REJECTED && !promise->handled){
        if(unhandled == NULL)
            unhandled = newList();
        List_Append(unhandled,promise_value);
    }
}

static value_t *async_error_value(const char *message){
    value_t *error = makeMap();
    Value_map_set_name(error,"message",makeString(message));
    return error;
}

void promise_resolve(value_t *promise_value, value_t *value){
    promise_t *promise = AS_NATIVE(promise_value);
    if(promise->state != PROMISE_PENDING || promise->locked)
        return;

    if(promise_is(value)){
        if(value == promise_value){
            promise_settle(promise_value,PROMISE_REJECTED,
                async_error_value("une promesse ne peut pas se résoudre avec elle-même"));
            return;
        }
        promise->locked = true;
        reaction_t *reaction = reaction_new(REACT_ADOPT);
        reaction->target = promise_value;
        promise_add_reaction(value,reaction);
        return;
    }

    promise_settle(promise_value,PROMISE_FULFILLED,value);
}

void promise_reject(value_t *promise_value, value_t *reason){
    promise_t *promise = AS_NATIVE(promise_value);
    if(promise->locked)
        return;
    promise_settle(promise_value,PROMISE_REJECTED,reason);
}

value_t *promise_resolved(value_t *value){
    if(promise_is(value))
        return value;
    value_t *promise = promise_new();
    promise_resolve(promise,value);
    return promise;
}

value_t *promise_rejected(value_t *reason){
    value_t *promise = promise_new();
    promise_reject(promise,reason);
    return promise;
}


//                          ===================================== $EXECUTION ==============================================


static void fiber_run(fiber_t *fiber){
    try_frame_t frame;
    error_try_push(&frame);

    if(setjmp(frame.jump) == 0){
        visitor_t *visitor = &fiber->visitor;
        switch(fiber->kind){
            case FIBER_JOB:
                fiber->job(visitor,fiber->data);
                break;
            case FIBER_ASYNC:
                promise_resolve(fiber->promise,visitor_call_body(visitor,fiber->node,fiber->function,fiber->args,fiber->argc));
                break;
            case FIBER_CALL:
                promise_resolve(fiber->promise,visitor_call(visitor,fiber->node,fiber->function,fiber->args,fiber->argc));
                break;
            case FIBER_FINALLY:{
                value_t *result = visitor_call(visitor,fiber->node,fiber->function,NULL,0);
                async_await(visitor,fiber->node,result);
                promise_t *original = AS_NATIVE(fiber->original);
                if(original->state == PROMISE_FULFILLED)
                    promise_resolve(fiber->promise,original->value);
                else
                    promise_reject(fiber->promise,original->value);
                break;
            }
        }
        error_try_pop(&frame);
        return;
    }

    if(fiber->promise != NULL)
        promise_reject(fiber->promise,frame.error);
    else
        error_fatal_value(&fiber->visitor,fiber->node,frame.error,NULL);
}

static void job_run(job_t *job){
    // La réaction est rendue avant d'agir : la fibre réveillée peut appeler exit().
    reaction_t copy = *job->reaction;
    reaction_t *reaction = &copy;
    free(job->reaction);
    promise_t *source = AS_NATIVE(job->source);
    bool rejected = source->state == PROMISE_REJECTED;

    switch(reaction->kind){
        case REACT_FIBER:
            fiber_resume(reaction->fiber);
            break;
        case REACT_ADOPT:
            ((promise_t*)AS_NATIVE(reaction->target))->locked = false;
            promise_settle(reaction->target,source->state,source->value);
            break;
        case REACT_THEN:{
            value_t *handler = rejected ? reaction->on_rejected : reaction->on_fulfilled;
            if(handler == NULL){
                promise_settle(reaction->target,source->state,source->value);
                break;
            }
            fiber_t *fiber = fiber_new(FIBER_CALL);
            fiber_set_call(fiber,NULL,handler,&source->value,1);
            fiber->promise = reaction->target;
            fiber_resume(fiber);
            break;
        }
        case REACT_FINALLY:{
            fiber_t *fiber = fiber_new(FIBER_FINALLY);
            fiber_set_call(fiber,NULL,reaction->on_fulfilled,NULL,0);
            fiber->promise = reaction->target;
            fiber->original = job->source;
            fiber_resume(fiber);
            break;
        }
        case REACT_NATIVE:
            reaction->native(reaction->state,reaction->index,source->value,rejected);
            break;
    }
}

value_t *async_call(visitor_t *visitor, ast_t *node, value_t *function, value_t **args, int argc){
    (void)visitor;
    if(fiber_depth >= FIBER_MAX_DEPTH)
        visitor_error(node,"trop d'appels async imbriqués : la récursion ne s'arrête peut-être jamais");
    value_t *promise = promise_new();
    fiber_t *fiber = fiber_new(FIBER_ASYNC);
    fiber_set_call(fiber,node,function,args,argc);
    fiber->promise = promise;
    fiber_resume(fiber);
    return promise;
}

value_t *async_spawn(value_t *function, value_t **args, int argc){
    value_t *promise = promise_new();
    fiber_t *fiber = fiber_new(FIBER_CALL);
    fiber_set_call(fiber,NULL,function,args,argc);
    fiber->promise = promise;
    fiber_resume(fiber);
    return promise;
}

void async_spawn_job(async_job_t job, void *data){
    fiber_t *fiber = fiber_new(FIBER_JOB);
    fiber->job = job;
    fiber->data = data;
    fiber_resume(fiber);
}


//                          ===================================== $BOUCLE ==============================================


typedef struct{
    double when;
    uint64_t order;        // deux minuteries à la même heure partent dans leur ordre de création
    double id;
    double interval;       // setInterval : > 0
    value_t *promise;      // sleep
    value_t *callback;     // setTimeout
    value_t *args;         // une liste
}ceflo_timer_t;

static ceflo_timer_t **timers;
static int timer_count;
static int timer_capacity;
static uint64_t timer_order;
static double timer_next_id = 1;

struct ASYNC_WATCH{
    int fd;
    short events;
    value_t *promise;           // attente unique : réglée avec les événements
    double deadline;            // < 0 : pas de limite
    async_watch_func_t callback;
    void *data;
    bool active;
    struct ASYNC_WATCH *next;
};

static async_watch_t *watches;
static int watch_count;          // les surveillances actives

double async_now(void){
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1e6;
}

static bool timer_before(ceflo_timer_t *a, ceflo_timer_t *b){
    return a->when < b->when || (a->when == b->when && a->order < b->order);
}

static void timer_swap(int a, int b){
    ceflo_timer_t *saved = timers[a];
    timers[a] = timers[b];
    timers[b] = saved;
}

static void timer_sift_up(int index){
    while(index > 0){
        int parent = (index - 1) / 2;
        if(!timer_before(timers[index],timers[parent]))
            break;
        timer_swap(index,parent);
        index = parent;
    }
}

static void timer_sift_down(int index){
    while(true){
        int smallest = index;
        int left = index * 2 + 1;
        int right = left + 1;
        if(left < timer_count && timer_before(timers[left],timers[smallest]))
            smallest = left;
        if(right < timer_count && timer_before(timers[right],timers[smallest]))
            smallest = right;
        if(smallest == index)
            return;
        timer_swap(index,smallest);
        index = smallest;
    }
}

static void timer_insert(ceflo_timer_t *timer){
    if(timer_count == timer_capacity){
        timer_capacity = timer_capacity == 0 ? 16 : timer_capacity * 2;
        timers = ceflo_realloc(timers,(size_t)timer_capacity * sizeof(ceflo_timer_t*));
    }
    timer->order = timer_order++;
    timers[timer_count] = timer;
    timer_count += 1;
    timer_sift_up(timer_count - 1);
}

static ceflo_timer_t *timer_remove_at(int index){
    ceflo_timer_t *timer = timers[index];
    timer_count -= 1;
    if(index != timer_count){
        timers[index] = timers[timer_count];
        timer_sift_down(index);
        timer_sift_up(index);
    }
    return timer;
}

static ceflo_timer_t *timer_new(double delay){
    ceflo_timer_t *timer = ceflo_alloc(sizeof(*timer));
    if(!isfinite(delay) || delay < 0)
        delay = 0;
    timer->when = async_now() + delay;
    timer->id = timer_next_id++;
    return timer;
}

static void timer_fire(ceflo_timer_t *timer){
    if(timer->promise != NULL){
        promise_resolve(timer->promise,makeNone());
        free(timer);
        return;
    }

    value_t *callback = timer->callback;
    value_t *args = timer->args;
    gc_temp_push(callback);
    gc_temp_push(args);

    if(timer->interval > 0){
        double now = async_now();
        timer->when += timer->interval;
        if(timer->when < now)
            timer->when = now;
        timer_insert(timer);
    }else{
        free(timer);
    }

    async_spawn(callback,(value_t**)AS_LIST(args)->Item,AS_LIST(args)->Size);
}

async_watch_t *async_watch(int fd, short events, async_watch_func_t callback, void *data){
    async_watch_t *watch = ceflo_alloc(sizeof(*watch));
    watch->fd = fd;
    watch->events = events;
    watch->deadline = -1;
    watch->callback = callback;
    watch->data = data;
    watch->active = true;
    watch->next = watches;
    watches = watch;
    watch_count += 1;
    return watch;
}

void async_unwatch(async_watch_t *watch){
    if(watch != NULL && watch->active){
        watch->active = false;
        watch_count -= 1;
    }
}

static void watch_sweep(void){
    async_watch_t **link = &watches;
    while(*link != NULL){
        async_watch_t *watch = *link;
        if(watch->active){
            link = &watch->next;
        }else{
            *link = watch->next;
            free(watch);
        }
    }
}

static void async_check_unhandled(void){
    if(unhandled == NULL || unhandled->Size == 0)
        return;

    for(int i = 0; i < unhandled->Size; i++){
        value_t *promise_value = List_Get(unhandled,i);
        promise_t *promise = AS_NATIVE(promise_value);
        if(!promise->handled)
            error_fatal_value(&async_visitor,NULL,promise->value,NULL);
    }
    unhandled->Size = 0;
}

static void loop_drain(bool check_unhandled){
    job_t job;
    while(job_pop(&job)){
        // Sortie de la file, la tâche n'est plus marquée par async_mark : les temporaires la gardent.
        size_t mark = gc_temp_mark();
        gc_temp_push(job.source);
        gc_temp_push(job.reaction->on_fulfilled);
        gc_temp_push(job.reaction->on_rejected);
        gc_temp_push(job.reaction->target);
        gc_temp_push(job.reaction->state);
        job_run(&job);
        gc_temp_reset(mark);
    }
    if(check_unhandled)
        async_check_unhandled();
}

static bool loop_has_work(void){
    return timer_count > 0 || watch_count > 0;
}

/**
 * @brief attend la prochaine minuterie ou le prochain descripteur prêt, puis les traite
 */
static void loop_wait(void){
    watch_sweep();

    double now = async_now();
    bool has_deadline = timer_count > 0;
    double wait = timer_count > 0 ? timers[0]->when - now : 0;
    for(async_watch_t *watch = watches; watch != NULL; watch = watch->next){
        if(watch->active && watch->deadline >= 0 && (!has_deadline || watch->deadline - now < wait)){
            wait = watch->deadline - now;
            has_deadline = true;
        }
    }

    int count = watch_count;
    struct pollfd *polls = ceflo_alloc(sizeof(struct pollfd) * (size_t)(count > 0 ? count : 1));
    async_watch_t **owners = ceflo_alloc(sizeof(async_watch_t*) * (size_t)(count > 0 ? count : 1));
    int used = 0;
    for(async_watch_t *watch = watches; watch != NULL && used < count; watch = watch->next){
        polls[used] = (struct pollfd){.fd = watch->fd, .events = watch->events};
        owners[used] = watch;
        used += 1;
    }

    int timeout = !has_deadline ? -1 : (int)ceil(wait > 0 ? wait : 0);
    fflush(stdout);
    int ready = poll(polls,(nfds_t)used,timeout);

    if(ready > 0){
        for(int i = 0; i < used; i++){
            async_watch_t *watch = owners[i];
            if(polls[i].revents == 0 || !watch->active)
                continue;
            if(watch->promise != NULL){
                async_unwatch(watch);
                promise_resolve(watch->promise,makeNumber(polls[i].revents));
            }else{
                watch->callback(watch,watch->data,polls[i].revents);
            }
        }
    }
    free(polls);
    free(owners);

    now = async_now();
    for(async_watch_t *watch = watches; watch != NULL; watch = watch->next){
        if(watch->active && watch->promise != NULL && watch->deadline >= 0 && watch->deadline <= now){
            async_unwatch(watch);
            promise_resolve(watch->promise,makeNumber(0));
        }
    }

    // Seulement les minuteries déjà dues : un setInterval(f, 0) ne bloque pas la boucle.
    int due = 0;
    while(timer_count > 0 && timers[0]->when <= now && due < 1000){
        timer_fire(timer_remove_at(0));
        due += 1;
    }
}

void async_run(void){
    size_t mark = gc_temp_mark();
    while(true){
        loop_drain(true);
        if(!loop_has_work())
            break;
        loop_wait();
        gc_temp_reset(mark);
    }
}

static void loop_run_until(value_t *promise, ast_t *node){
    size_t mark = gc_temp_mark();
    while(true){
        loop_drain(true);
        if(!promise_is_pending(promise))
            break;
        if(!loop_has_work())
            visitor_error(node,"`await` attend une promesse que plus rien ne peut régler");
        loop_wait();
        gc_temp_reset(mark);
    }
    gc_temp_reset(mark);
}

/**
 * @brief comme en JavaScript, `await` laisse toujours passer les microtâches en attente,
 *        même devant une valeur déjà prête : l'ordre d'exécution ne dépend pas de l'état
 *        de la promesse.
 */
value_t *async_await(visitor_t *visitor, ast_t *node, value_t *value){
    if(!promise_is(value)){
        if(fiber_current == NULL){
            loop_drain(false);
            return value;
        }
        value = promise_resolved(value);
    }

    promise_t *promise = AS_NATIVE(value);
    promise->handled = true;

    if(fiber_current != NULL){
        reaction_t *reaction = reaction_new(REACT_FIBER);
        reaction->fiber = fiber_current;
        promise_add_reaction(value,reaction);
        fiber_yield();
    }else if(promise->state == PROMISE_PENDING){
        loop_run_until(value,node);
    }else{
        loop_drain(false);
    }

    if(promise->state == PROMISE_FULFILLED)
        return promise->value;
    error_throw(visitor,node,promise->value);
}

int async_wait_fd(visitor_t *visitor, ast_t *node, int fd, short events, double timeout_ms){
    value_t *promise = promise_new();
    async_watch_t *watch = async_watch(fd,events,NULL,NULL);
    watch->promise = promise;
    watch->deadline = timeout_ms >= 0 ? async_now() + timeout_ms : -1;
    value_t *result = async_await(visitor,node,promise);
    return (int)AS_NUMBER(result);
}


//                          ===================================== $GC ==============================================


static void async_mark(void){
    for(fiber_t *fiber = fibers; fiber != NULL; fiber = fiber->next){
        gc_mark_value(fiber->function);
        gc_mark_value(fiber->promise);
        gc_mark_value(fiber->original);
        for(int i = 0; i < fiber->argc; i++)
            gc_mark_value(fiber->args[i]);
    }

    for(size_t i = 0; i < jobs_size; i++){
        job_t *job = &jobs[(jobs_head + i) % jobs_capacity];
        gc_mark_value(job->source);
        gc_mark_value(job->reaction->on_fulfilled);
        gc_mark_value(job->reaction->on_rejected);
        gc_mark_value(job->reaction->target);
        gc_mark_value(job->reaction->state);
    }

    for(int i = 0; i < timer_count; i++){
        gc_mark_value(timers[i]->promise);
        gc_mark_value(timers[i]->callback);
        gc_mark_value(timers[i]->args);
    }

    for(async_watch_t *watch = watches; watch != NULL; watch = watch->next)
        gc_mark_value(watch->promise);

    if(unhandled != NULL){
        for(int i = 0; i < unhandled->Size; i++)
            gc_mark_value(List_Get(unhandled,i));
    }
}


//                          ===================================== $METHODES ==============================================


static bool async_is_callable(value_t *value){
    return value->type == FUNCTION || value->type == BUILTIN;
}

static value_t *async_check_callable(ast_t *node, const char *name, value_t *value){
    if(value->type == NONE)
        return NULL;
    if(!async_is_callable(value))
        visitor_error(node,"`%s` attend une fonction, pas %s",name,Value_type_name(value));
    return value;
}

static value_t *promise_then(value_t *self, value_t *on_fulfilled, value_t *on_rejected){
    value_t *derived = promise_new();
    reaction_t *reaction = reaction_new(REACT_THEN);
    reaction->on_fulfilled = on_fulfilled;
    reaction->on_rejected = on_rejected;
    reaction->target = derived;
    promise_add_reaction(self,reaction);
    return derived;
}

static value_t *promise_method_then(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc){
    (void)visitor;
    if(argc != 1 && argc != 2)
        visitor_error(node,"`then` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    return promise_then(self,async_check_callable(node,"then",args[0]),
        argc == 2 ? async_check_callable(node,"then",args[1]) : NULL);
}

static value_t *promise_method_catch(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"catch",argc,1);
    return promise_then(self,NULL,async_check_callable(node,"catch",args[0]));
}

static value_t *promise_method_finally(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"finally",argc,1);
    value_t *callback = async_check_callable(node,"finally",args[0]);
    if(callback == NULL)
        return promise_then(self,NULL,NULL);

    value_t *derived = promise_new();
    reaction_t *reaction = reaction_new(REACT_FINALLY);
    reaction->on_fulfilled = callback;
    reaction->target = derived;
    promise_add_reaction(self,reaction);
    return derived;
}


//                          ===================================== $PROMISE ==============================================


static value_t *promise_global;

value_t *async_promise_global(void){
    return promise_global;
}

static value_t *async_bound_resolve(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)node;
    promise_resolve(visitor->bound,argc > 0 ? args[0] : makeNone());
    return makeNone();
}

static value_t *async_bound_reject(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)node;
    promise_reject(visitor->bound,argc > 0 ? args[0] : makeNone());
    return makeNone();
}

/**
 * @brief new Promise(lfunc(resolve, reject) { }) : la fonction est appelée tout de suite.
 *        Une erreur lancée dedans rejette la promesse.
 */
value_t *async_promise_construct(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    Value_check_args(node,"Promise",argc,1);
    if(!async_is_callable(args[0]))
        visitor_error(node,"`Promise` attend une fonction, pas %s",Value_type_name(args[0]));

    value_t *promise = promise_new();
    value_t *functions[2] = {
        makeBuiltinBound("resolve",&async_bound_resolve,promise),
        makeBuiltinBound("reject",&async_bound_reject,promise),
    };

    // Une erreur saute par-dessus visitor_call : la portée et les temporaires reviennent ici.
    scope_t *scope = visitor->scope;
    size_t mark = gc_temp_mark();

    try_frame_t frame;
    error_try_push(&frame);
    if(setjmp(frame.jump) == 0){
        visitor_call(visitor,node,args[0],functions,2);
        error_try_pop(&frame);
    }else{
        visitor->scope = scope;
        visitor->signal = SIGNAL_NONE;
        gc_temp_reset(mark);
        gc_temp_push(promise);
        promise_reject(promise,frame.error);
    }
    return promise;
}

static value_t *async_Promise_resolve(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;(void)node;
    return promise_resolved(argc > 0 ? args[0] : makeNone());
}

static value_t *async_Promise_reject(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;(void)node;
    return promise_rejected(argc > 0 ? args[0] : makeNone());
}

// Promise.withResolvers() : { promise, resolve, reject }
static value_t *async_Promise_withResolvers(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;(void)args;
    Value_check_args(node,"withResolvers",argc,0);
    value_t *promise = promise_new();
    value_t *result = makeMap();
    Value_map_set_name(result,"promise",promise);
    Value_map_set_name(result,"resolve",makeBuiltinBound("resolve",&async_bound_resolve,promise));
    Value_map_set_name(result,"reject",makeBuiltinBound("reject",&async_bound_reject,promise));
    return result;
}

/*
    Promise.all et ses cousines : l'état partagé est une liste
        [ la promesse à régler , les résultats , le nombre qui manque ]
*/
static value_t *combine_target(value_t *state){ return AS_LIST(state)->Item[0]; }
static value_t *combine_results(value_t *state){ return AS_LIST(state)->Item[1]; }

static bool combine_count_down(value_t *state){
    double left = AS_NUMBER((value_t*)AS_LIST(state)->Item[2]) - 1;
    AS_LIST(state)->Item[2] = makeNumber(left);
    return left <= 0;
}

static void combine_all(value_t *state, int index, value_t *value, bool rejected){
    if(rejected){
        promise_reject(combine_target(state),value);
        return;
    }
    AS_LIST(combine_results(state))->Item[index] = value;
    if(combine_count_down(state))
        promise_resolve(combine_target(state),combine_results(state));
}

static void combine_settled(value_t *state, int index, value_t *value, bool rejected){
    value_t *outcome = makeMap();
    Value_map_set_name(outcome,"status",makeString(rejected ? "rejected" : "fulfilled"));
    Value_map_set_name(outcome,rejected ? "reason" : "value",value);
    AS_LIST(combine_results(state))->Item[index] = outcome;
    if(combine_count_down(state))
        promise_resolve(combine_target(state),combine_results(state));
}

static void combine_race(value_t *state, int index, value_t *value, bool rejected){
    (void)index;
    if(rejected)
        promise_reject(combine_target(state),value);
    else
        promise_resolve(combine_target(state),value);
}

static void combine_any(value_t *state, int index, value_t *value, bool rejected){
    if(!rejected){
        promise_resolve(combine_target(state),value);
        return;
    }
    AS_LIST(combine_results(state))->Item[index] = value;
    if(combine_count_down(state)){
        value_t *error = async_error_value("toutes les promesses ont été rejetées");
        Value_map_set_name(error,"erreurs",combine_results(state));
        promise_reject(combine_target(state),error);
    }
}

static value_t *async_combine(ast_t *node, const char *name, value_t **args, int argc, reaction_native_t native, bool empty_resolves){
    Value_check_args(node,name,argc,1);
    Value_check_type(node,name,args[0],LIST);

    list_t *items = AS_LIST(args[0]);
    value_t *target = promise_new();
    value_t *results = makeList();
    for(int i = 0; i < items->Size; i++)
        Value_list_append(results,makeNone());

    value_t *state = makeList();
    Value_list_append(state,target);
    Value_list_append(state,results);
    Value_list_append(state,makeNumber(items->Size));

    // Promise.race([]) ne se règle jamais, comme en JavaScript.
    if(items->Size == 0){
        if(empty_resolves)
            promise_resolve(target,results);
        else if(native == combine_any)
            promise_reject(target,async_error_value("toutes les promesses ont été rejetées"));
        return target;
    }

    for(int i = 0; i < items->Size; i++){
        value_t *item = promise_resolved(items->Item[i]);
        reaction_t *reaction = reaction_new(REACT_NATIVE);
        reaction->native = native;
        reaction->state = state;
        reaction->index = i;
        promise_add_reaction(item,reaction);
    }
    return target;
}

static value_t *async_Promise_all(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return async_combine(node,"all",args,argc,combine_all,true);
}

static value_t *async_Promise_allSettled(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return async_combine(node,"allSettled",args,argc,combine_settled,true);
}

static value_t *async_Promise_race(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return async_combine(node,"race",args,argc,combine_race,false);
}

static value_t *async_Promise_any(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return async_combine(node,"any",args,argc,combine_any,false);
}


//                          ===================================== $MINUTERIES ==============================================


static double async_delay(ast_t *node, const char *name, value_t *value){
    Value_check_type(node,name,value,NUMBER);
    return AS_NUMBER(value);
}

// sleep(ms) : une promesse tenue après ms millisecondes
static value_t *async_sleep(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"sleep",argc,1);
    ceflo_timer_t *timer = timer_new(async_delay(node,"sleep",args[0]));
    timer->promise = promise_new();
    timer_insert(timer);
    return timer->promise;
}

static value_t *async_set_timer(ast_t *node, const char *name, value_t **args, int argc, bool repeat){
    if(argc < 1)
        visitor_error(node,"`%s` prend au moins une fonction",name);
    if(!async_is_callable(args[0]))
        visitor_error(node,"`%s` attend une fonction, pas %s",name,Value_type_name(args[0]));

    double delay = argc >= 2 ? async_delay(node,name,args[1]) : 0;
    ceflo_timer_t *timer = timer_new(delay);
    timer->callback = args[0];
    timer->args = makeList();
    for(int i = 2; i < argc; i++)
        Value_list_append(timer->args,args[i]);
    if(repeat)
        timer->interval = delay >= 1 ? delay : 1;
    timer_insert(timer);
    return makeNumber(timer->id);
}

// setTimeout(f, ms, arguments...) : l'identifiant, pour clearTimeout
static value_t *async_setTimeout(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return async_set_timer(node,"setTimeout",args,argc,false);
}

static value_t *async_setInterval(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return async_set_timer(node,"setInterval",args,argc,true);
}

static value_t *async_clearTimeout(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"clearTimeout",argc,1);
    if(args[0]->type != NUMBER)
        return makeBool(false);
    for(int i = 0; i < timer_count; i++){
        if(timers[i]->id == AS_NUMBER(args[0])){
            free(timer_remove_at(i));
            return makeBool(true);
        }
    }
    return makeBool(false);
}


//                          ===================================== $TABLE ==============================================


typedef struct{
    const char *name;
    ceflo_func_t func;
}async_function;

static const async_function Async_List[] = {
    {"sleep",&async_sleep},
    {"setTimeout",&async_setTimeout},
    {"setInterval",&async_setInterval},
    {"clearTimeout",&async_clearTimeout},
    {"clearInterval",&async_clearTimeout},
    {NULL,NULL}
};

static const async_function Promise_List[] = {
    {"resolve",&async_Promise_resolve},
    {"reject",&async_Promise_reject},
    {"all",&async_Promise_all},
    {"allSettled",&async_Promise_allSettled},
    {"race",&async_Promise_race},
    {"any",&async_Promise_any},
    {"withResolvers",&async_Promise_withResolvers},
    {NULL,NULL}
};

void async_define_all(scope_t *scope){
    async_builtins = scope;
    async_visitor.builtins = scope;
    async_visitor.scope = scope;
    Value_register_class(&promise_class);
    gc_add_marker(async_mark);

    for(const async_function *item = Async_List; item->name != NULL; item++)
        scope_define(scope,item->name,makeBuiltin(item->name,item->func));

    promise_global = makeMap();
    gc_root(promise_global);
    for(const async_function *item = Promise_List; item->name != NULL; item++)
        Value_map_set_name(promise_global,item->name,makeBuiltin(item->name,item->func));
    scope_define(scope,"Promise",promise_global)->is_const = true;
}

/**
 * @brief tout libérer à la sortie. exit() peut être appelé depuis une fibre : sa pile
 *        est celle où l'on se trouve, elle n'est donc pas rendue au système.
 */
void async_free(void){
    fiber_t *fiber = fibers;
    while(fiber != NULL){
        fiber_t *next = fiber->next;
        if(fiber != fiber_current){
            gc_temps_free(fiber->temps);
            munmap(fiber->stack,FIBER_STACK_SIZE);
            free(fiber->args);
            free(fiber);
        }
        fiber = next;
    }
    fibers = NULL;

    while(stack_pool_size > 0)
        munmap(stack_pool[--stack_pool_size],FIBER_STACK_SIZE);

    job_t job;
    while(job_pop(&job))
        free(job.reaction);
    free(jobs);
    jobs = NULL;
    jobs_capacity = jobs_head = jobs_size = 0;

    for(int i = 0; i < timer_count; i++)
        free(timers[i]);
    free(timers);
    timers = NULL;
    timer_count = timer_capacity = 0;

    for(async_watch_t *watch = watches; watch != NULL; watch = watch->next)
        watch->active = false;
    watch_count = 0;
    watch_sweep();

    List_Free(unhandled);
    unhandled = NULL;
}
