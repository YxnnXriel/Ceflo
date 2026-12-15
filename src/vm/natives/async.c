/**
 * @file async.c
 * @brief promesses, microtâches, minuteries et boucle d'événements de la VM.
 *
 * [NOTE]
 *      Même fonctionnement que src/async.c, sans piles C à part : une fibre
 *      est suspendue et reprise par la VM (vm.c, async.h).
 *
 *      Une promesse réglée ne réveille personne directement : elle range ses
 *      réactions dans la file des microtâches. La boucle les exécute, puis
 *      attend les minuteries et les descripteurs (poll) quand la file est vide.
 *
 *      Une promesse rejetée que personne n'écoute, une fois la file vidée, est
 *      une erreur fatale, comme une erreur qui n'est pas rattrapée.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <poll.h>

#include "ceflo.h"
#include "async.h"
#include "memory.h"
#include "str.h"


//                          ===================================== $PROMESSES ==============================================


typedef enum{
    REACT_FIBER,      // réveille une fibre qui attend
    REACT_THEN,       // then(on_fulfilled, on_rejected)
    REACT_FINALLY,    // finally(callback)
    REACT_ADOPT,      // une promesse résolue avec celle-ci suit son règlement
    REACT_NATIVE,     // Promise.all et ses cousines, la fin d'un finally
}ReactionKind;

typedef struct Reaction{
    ReactionKind kind;
    Fiber *fiber;
    Value on_fulfilled;
    Value on_rejected;
    Value state;
    ObjPromise *target;
    int index;
    ReactionNative native;
    struct Reaction *next;
}Reaction;

static Reaction *reaction_new(ReactionKind kind){
    Reaction *reaction = ceflo_alloc(sizeof(Reaction));
    memset(reaction,0,sizeof(Reaction));
    reaction->kind = kind;
    reaction->on_fulfilled = NONE_VAL;
    reaction->on_rejected = NONE_VAL;
    reaction->state = NONE_VAL;
    return reaction;
}

static void reaction_mark(VM *vm, Reaction *reaction){
    gc_mark_value(vm,reaction->on_fulfilled);
    gc_mark_value(vm,reaction->on_rejected);
    gc_mark_value(vm,reaction->state);
    gc_mark_object(vm,(Obj*)reaction->target);
}

void async_blacken_promise(VM *vm, ObjPromise *promise){
    gc_mark_value(vm,promise->value);
    for(Reaction *reaction = promise->first; reaction != NULL; reaction = reaction->next)
        reaction_mark(vm,reaction);
}

void async_free_promise(ObjPromise *promise){
    Reaction *reaction = promise->first;
    while(reaction != NULL){
        Reaction *next = reaction->next;
        free(reaction);
        reaction = next;
    }
    promise->first = promise->last = NULL;
}

static const char *promise_state_name(ObjPromise *promise){
    switch(promise->state){
        case PROMISE_PENDING: return "pending";
        case PROMISE_FULFILLED: return "fulfilled";
        default: return "rejected";
    }
}

static Value map_get_name(VM *vm, Value map, const char *name){
    Value value;
    if(IS_MAP(map) && map_get(AS_MAP(map),OBJ_VAL(string_from(vm,name)),&value))
        return value;
    return UNDEFINED_VAL;
}

static void map_set_name(VM *vm, ObjMap *map, const char *name, Value value){
    map_set(vm,map,OBJ_VAL(string_from(vm,name)),value);
}

void async_print_promise(VM *vm, buffer_t *buffer, ObjPromise *promise){
    Buffer_Append_Str(buffer,"<Promise ");
    Buffer_Append_Str(buffer,promise_state_name(promise));
    if(promise->state != PROMISE_PENDING){
        Buffer_Append_Str(buffer," : ");
        Value value = promise->value;
        if(promise->state == PROMISE_REJECTED){
            Value message = map_get_name(vm,value,"message");
            if(!IS_UNDEFINED(message))
                value = message;
        }
        vm_value_to_buffer(vm,buffer,value);
    }
    Buffer_Append_Char(buffer,'>');
}


//                          ===================================== $MICROTACHES ==============================================


typedef struct{
    Reaction *reaction;
    ObjPromise *source;     // la promesse réglée
}Job;

static Job *jobs;
static size_t jobs_head;
static size_t jobs_size;
static size_t jobs_capacity;

// Les promesses rejetées sans personne pour les écouter.
static ObjPromise **unhandled;
static int unhandled_count;
static int unhandled_capacity;

static void job_push(Reaction *reaction, ObjPromise *source){
    if(jobs_size == jobs_capacity){
        size_t capacity = jobs_capacity == 0 ? 64 : jobs_capacity * 2;
        Job *grown = ceflo_alloc(capacity * sizeof(Job));
        for(size_t i = 0; i < jobs_size; i++)
            grown[i] = jobs[(jobs_head + i) % jobs_capacity];
        free(jobs);
        jobs = grown;
        jobs_head = 0;
        jobs_capacity = capacity;
    }
    jobs[(jobs_head + jobs_size) % jobs_capacity] = (Job){reaction,source};
    jobs_size += 1;
}

static bool job_pop(Job *job){
    if(jobs_size == 0)
        return false;
    *job = jobs[jobs_head];
    jobs_head = (jobs_head + 1) % jobs_capacity;
    jobs_size -= 1;
    return true;
}

static void promise_add_reaction(ObjPromise *promise, Reaction *reaction){
    promise->handled = true;
    if(promise->state != PROMISE_PENDING){
        job_push(reaction,promise);
        return;
    }
    if(promise->last != NULL)
        promise->last->next = reaction;
    else
        promise->first = reaction;
    promise->last = reaction;
}

static void promise_settle(ObjPromise *promise, PromiseState state, Value value){
    if(promise->state != PROMISE_PENDING)
        return;

    promise->state = state;
    promise->value = value;

    Reaction *reaction = promise->first;
    promise->first = promise->last = NULL;
    while(reaction != NULL){
        Reaction *next = reaction->next;
        reaction->next = NULL;
        job_push(reaction,promise);
        reaction = next;
    }

    if(state == PROMISE_REJECTED && !promise->handled){
        if(unhandled_count == unhandled_capacity){
            unhandled_capacity = unhandled_capacity == 0 ? 16 : unhandled_capacity * 2;
            unhandled = ceflo_realloc(unhandled,sizeof(ObjPromise*) * (size_t)unhandled_capacity);
        }
        unhandled[unhandled_count++] = promise;
    }
}

static Value async_error_value(VM *vm, const char *message){
    ObjMap *error = map_new(vm);
    map_set_name(vm,error,"message",OBJ_VAL(string_from(vm,message)));
    return OBJ_VAL(error);
}

void promise_resolve(VM *vm, ObjPromise *promise, Value value){
    if(promise->state != PROMISE_PENDING || promise->locked)
        return;

    if(IS_PROMISE(value)){
        if(AS_PROMISE(value) == promise){
            promise_settle(promise,PROMISE_REJECTED,
                async_error_value(vm,"une promesse ne peut pas se résoudre avec elle-même"));
            return;
        }
        promise->locked = true;
        Reaction *reaction = reaction_new(REACT_ADOPT);
        reaction->target = promise;
        promise_add_reaction(AS_PROMISE(value),reaction);
        return;
    }

    promise_settle(promise,PROMISE_FULFILLED,value);
}

void promise_reject(VM *vm, ObjPromise *promise, Value reason){
    (void)vm;
    if(promise->locked)
        return;
    promise_settle(promise,PROMISE_REJECTED,reason);
}

ObjPromise *promise_resolved(VM *vm, Value value){
    if(IS_PROMISE(value))
        return AS_PROMISE(value);
    ObjPromise *promise = promise_new(vm);
    promise_resolve(vm,promise,value);
    return promise;
}

void promise_on_settle(VM *vm, ObjPromise *promise, ReactionNative native, Value state){
    (void)vm;
    Reaction *reaction = reaction_new(REACT_NATIVE);
    reaction->native = native;
    reaction->state = state;
    promise_add_reaction(promise,reaction);
}

void promise_wake_fiber(VM *vm, ObjPromise *promise, Fiber *fiber){
    (void)vm;
    Reaction *reaction = reaction_new(REACT_FIBER);
    reaction->fiber = fiber;
    promise_add_reaction(promise,reaction);
}


//                          ===================================== $EXECUTION ==============================================


// La fin d'un finally : la promesse dérivée prend le règlement de l'originale,
// sauf si le callback a échoué.
static void finally_done(VM *vm, Value state, int index, ObjPromise *source){
    (void)index;
    ObjPromise *target = AS_PROMISE(AS_LIST(state)->items[0]);
    ObjPromise *original = AS_PROMISE(AS_LIST(state)->items[1]);
    if(source->state == PROMISE_REJECTED)
        promise_reject(vm,target,source->value);
    else if(original->state == PROMISE_FULFILLED)
        promise_resolve(vm,target,original->value);
    else
        promise_reject(vm,target,original->value);
}

static void job_run(VM *vm, Job *job){
    // La réaction est rendue avant d'agir : la fibre réveillée peut appeler exit().
    Reaction copy = *job->reaction;
    Reaction *reaction = &copy;
    free(job->reaction);
    ObjPromise *source = job->source;
    bool rejected = source->state == PROMISE_REJECTED;

    // Sortie de la file, la tâche n'est plus marquée par async_mark : la pile la garde.
    Value *top = vm->stack_top;
    vm_push(vm,OBJ_VAL(source));
    vm_push(vm,reaction->on_fulfilled);
    vm_push(vm,reaction->on_rejected);
    vm_push(vm,reaction->state);
    vm_push(vm,reaction->target != NULL ? OBJ_VAL(reaction->target) : NONE_VAL);

    switch(reaction->kind){
        case REACT_FIBER:
            vm_fiber_resume(vm,reaction->fiber,source);
            break;
        case REACT_ADOPT:
            reaction->target->locked = false;
            promise_settle(reaction->target,source->state,source->value);
            break;
        case REACT_THEN:{
            Value handler = rejected ? reaction->on_rejected : reaction->on_fulfilled;
            if(IS_NONE(handler)){
                promise_settle(reaction->target,source->state,source->value);
                break;
            }
            vm_spawn(vm,handler,1,&source->value,reaction->target);
            break;
        }
        case REACT_FINALLY:{
            ObjPromise *done = vm_spawn(vm,reaction->on_fulfilled,0,NULL,NULL);
            ObjList *state = list_new(vm);
            list_append(vm,state,OBJ_VAL(reaction->target));
            list_append(vm,state,OBJ_VAL(source));
            Reaction *next = reaction_new(REACT_NATIVE);
            next->native = finally_done;
            next->state = OBJ_VAL(state);
            promise_add_reaction(done,next);
            break;
        }
        case REACT_NATIVE:
            reaction->native(vm,reaction->state,reaction->index,source);
            break;
    }
    vm->stack_top = top;
}


//                          ===================================== $BOUCLE ==============================================


typedef struct{
    double when;
    uint64_t order;        // deux minuteries à la même heure partent dans leur ordre de création
    double id;
    double interval;       // setInterval : > 0
    ObjPromise *promise;   // sleep
    Value callback;        // setTimeout
    ObjList *args;
}Timer;

static Timer **timers;
static int timer_count;
static int timer_capacity;
static uint64_t timer_order;
static double timer_next_id = 1;

struct AsyncWatch{
    int fd;
    short events;
    AsyncWatchFn callback;
    void (*release)(void *data);
    void *data;
    Value keep;             // gardée en vie tant que la surveillance est active
    double deadline;        // l'heure (async_now) où callback reçoit revents 0, ou -1
    bool active;
    struct AsyncWatch *next;
};

static AsyncWatch *watches;
static int watch_count;          // les surveillances actives

static double async_now(void){
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1e6;
}

static bool timer_before(Timer *a, Timer *b){
    return a->when < b->when || (a->when == b->when && a->order < b->order);
}

static void timer_swap(int a, int b){
    Timer *saved = timers[a];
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

static void timer_insert(Timer *timer){
    if(timer_count == timer_capacity){
        timer_capacity = timer_capacity == 0 ? 16 : timer_capacity * 2;
        timers = ceflo_realloc(timers,(size_t)timer_capacity * sizeof(Timer*));
    }
    timer->order = timer_order++;
    timers[timer_count] = timer;
    timer_count += 1;
    timer_sift_up(timer_count - 1);
}

static Timer *timer_remove_at(int index){
    Timer *timer = timers[index];
    timer_count -= 1;
    if(index != timer_count){
        timers[index] = timers[timer_count];
        timer_sift_down(index);
        timer_sift_up(index);
    }
    return timer;
}

static Timer *timer_new(double delay){
    Timer *timer = ceflo_alloc(sizeof(Timer));
    memset(timer,0,sizeof(Timer));
    if(!isfinite(delay) || delay < 0)
        delay = 0;
    timer->when = async_now() + delay;
    timer->id = timer_next_id++;
    timer->callback = NONE_VAL;
    return timer;
}

static void timer_fire(VM *vm, Timer *timer){
    if(timer->promise != NULL){
        promise_resolve(vm,timer->promise,NONE_VAL);
        free(timer);
        return;
    }

    Value callback = timer->callback;
    ObjList *args = timer->args;
    Value *top = vm->stack_top;
    vm_push(vm,callback);
    vm_push(vm,OBJ_VAL(args));

    if(timer->interval > 0){
        double now = async_now();
        timer->when += timer->interval;
        if(timer->when < now)
            timer->when = now;
        timer_insert(timer);
    }else{
        free(timer);
    }

    vm_spawn(vm,callback,args->count,args->items,NULL);
    vm->stack_top = top;
}

AsyncWatch *async_watch(int fd, short events, AsyncWatchFn callback, void *data, void (*release)(void *data), Value keep){
    AsyncWatch *watch = ceflo_alloc(sizeof(AsyncWatch));
    watch->fd = fd;
    watch->events = events;
    watch->callback = callback;
    watch->release = release;
    watch->data = data;
    watch->keep = keep;
    watch->deadline = -1;
    watch->active = true;
    watch->next = watches;
    watches = watch;
    watch_count += 1;
    return watch;
}

void async_watch_set(AsyncWatch *watch, short events, double timeout){
    watch->events = events;
    watch->deadline = timeout >= 0 ? async_now() + timeout : -1;
}

void async_unwatch(AsyncWatch *watch){
    if(watch != NULL && watch->active){
        watch->active = false;
        watch_count -= 1;
    }
}

static void watch_sweep(void){
    AsyncWatch **link = &watches;
    while(*link != NULL){
        AsyncWatch *watch = *link;
        if(watch->active){
            link = &watch->next;
        }else{
            *link = watch->next;
            if(watch->release != NULL)
                watch->release(watch->data);
            free(watch);
        }
    }
}

static void check_unhandled(VM *vm){
    for(int i = 0; i < unhandled_count; i++){
        ObjPromise *promise = unhandled[i];
        if(!promise->handled)
            vm_fatal_value(vm,NULL,promise->value);
    }
    unhandled_count = 0;
}

static void loop_drain(VM *vm, bool check){
    Job job;
    while(job_pop(&job))
        job_run(vm,&job);
    if(check)
        check_unhandled(vm);
}

static bool loop_has_work(void){
    return timer_count > 0 || watch_count > 0;
}

// Attend la prochaine minuterie ou le prochain descripteur prêt, puis les traite.
static void loop_wait(VM *vm){
    watch_sweep();

    double now = async_now();
    bool has_deadline = timer_count > 0;
    double wait = timer_count > 0 ? timers[0]->when - now : 0;
    for(AsyncWatch *watch = watches; watch != NULL; watch = watch->next){
        if(!watch->active || watch->deadline < 0)
            continue;
        if(!has_deadline || watch->deadline - now < wait)
            wait = watch->deadline - now;
        has_deadline = true;
    }

    int count = watch_count;
    struct pollfd *polls = ceflo_alloc(sizeof(struct pollfd) * (size_t)(count > 0 ? count : 1));
    AsyncWatch **owners = ceflo_alloc(sizeof(AsyncWatch*) * (size_t)(count > 0 ? count : 1));
    int used = 0;
    for(AsyncWatch *watch = watches; watch != NULL && used < count; watch = watch->next){
        if(!watch->active)
            continue;
        polls[used] = (struct pollfd){.fd = watch->fd, .events = watch->events};
        owners[used] = watch;
        used += 1;
    }

    int timeout = !has_deadline ? -1 : (int)ceil(wait > 0 ? wait : 0);
    fflush(stdout);
    int ready = poll(polls,(nfds_t)used,timeout);

    // Un descripteur prêt, ou une surveillance dont le délai est passé (revents 0).
    now = async_now();
    for(int i = 0; i < used; i++){
        AsyncWatch *watch = owners[i];
        short revents = ready > 0 ? polls[i].revents : 0;
        if(!watch->active)
            continue;
        if(revents == 0 && (watch->deadline < 0 || watch->deadline > now))
            continue;
        watch->deadline = -1;
        watch->callback(vm,watch,watch->data,revents);
    }
    free(polls);
    free(owners);

    // Seulement les minuteries déjà dues : un setInterval(f, 0) ne bloque pas la boucle.
    now = async_now();
    int due = 0;
    while(timer_count > 0 && timers[0]->when <= now && due < 1000){
        timer_fire(vm,timer_remove_at(0));
        due += 1;
    }
}

void async_run(VM *vm){
    while(true){
        loop_drain(vm,true);
        if(!loop_has_work())
            break;
        loop_wait(vm);
    }
}

/*
    Comme en JavaScript, `await` laisse toujours passer les microtâches en
    attente, même devant une valeur déjà prête : l'ordre d'exécution ne
    dépend pas de l'état de la promesse.
*/
Value async_await_here(VM *vm, Value value){
    if(!IS_PROMISE(value)){
        loop_drain(vm,false);
        return value;
    }

    ObjPromise *promise = AS_PROMISE(value);
    promise->handled = true;
    vm_push(vm,value);      // gardée en vie pendant que la boucle tourne

    if(promise->state == PROMISE_PENDING){
        while(true){
            loop_drain(vm,true);
            if(promise->state != PROMISE_PENDING)
                break;
            if(!loop_has_work())
                vm_error(vm,"`await` attend une promesse que plus rien ne peut régler");
            loop_wait(vm);
        }
    }else{
        loop_drain(vm,false);
    }

    vm_pop(vm);
    if(promise->state == PROMISE_FULFILLED)
        return promise->value;
    vm_throw(vm,promise->value);
}


//                          ===================================== $GC ==============================================


static ObjNative *native_resolve;
static ObjNative *native_reject;


void async_mark(VM *vm){
    for(size_t i = 0; i < jobs_size; i++){
        Job *job = &jobs[(jobs_head + i) % jobs_capacity];
        gc_mark_object(vm,(Obj*)job->source);
        reaction_mark(vm,job->reaction);
    }

    for(int i = 0; i < timer_count; i++){
        gc_mark_object(vm,(Obj*)timers[i]->promise);
        gc_mark_value(vm,timers[i]->callback);
        gc_mark_object(vm,(Obj*)timers[i]->args);
    }

    for(AsyncWatch *watch = watches; watch != NULL; watch = watch->next)
        gc_mark_value(vm,watch->keep);

    for(int i = 0; i < unhandled_count; i++)
        gc_mark_object(vm,(Obj*)unhandled[i]);

    gc_mark_object(vm,(Obj*)native_resolve);
    gc_mark_object(vm,(Obj*)native_reject);
}


//                          ===================================== $METHODES ==============================================


static bool is_callable(Value value){
    return IS_CLOSURE(value) || IS_NATIVE(value) || IS_BOUND_METHOD(value);
}

static Value check_callable(VM *vm, const char *name, Value value){
    if(IS_NONE(value))
        return NONE_VAL;
    if(!is_callable(value))
        vm_error(vm,"`%s` attend une fonction, pas %s",name,value_type_name(value));
    return value;
}

static Value promise_then(VM *vm, ObjPromise *self, Value on_fulfilled, Value on_rejected){
    ObjPromise *derived = promise_new(vm);
    Reaction *reaction = reaction_new(REACT_THEN);
    reaction->on_fulfilled = on_fulfilled;
    reaction->on_rejected = on_rejected;
    reaction->target = derived;
    promise_add_reaction(self,reaction);
    return OBJ_VAL(derived);
}

Value async_promise_field(VM *vm, ObjPromise *promise, ObjString *name){
    if(strcmp(name->chars,"state") == 0)
        return OBJ_VAL(string_from(vm,promise_state_name(promise)));
    vm_error(vm,"`Promise` n'a pas d'attribut `%s`",name->chars);
}

Value async_promise_method(VM *vm, ObjPromise *promise, ObjString *name, int argc, Value *args, bool *found){
    *found = true;
    if(strcmp(name->chars,"then") == 0){
        if(argc != 1 && argc != 2)
            vm_error(vm,"`then` prend 1 ou 2 arguments, mais en reçoit %d",argc);
        Value on_fulfilled = check_callable(vm,"then",args[0]);
        Value on_rejected = argc == 2 ? check_callable(vm,"then",args[1]) : NONE_VAL;
        return promise_then(vm,promise,on_fulfilled,on_rejected);
    }
    if(strcmp(name->chars,"catch") == 0){
        native_check_args(vm,"catch",argc,1);
        return promise_then(vm,promise,NONE_VAL,check_callable(vm,"catch",args[0]));
    }
    if(strcmp(name->chars,"finally") == 0){
        native_check_args(vm,"finally",argc,1);
        Value callback = check_callable(vm,"finally",args[0]);
        if(IS_NONE(callback))
            return promise_then(vm,promise,NONE_VAL,NONE_VAL);
        ObjPromise *derived = promise_new(vm);
        Reaction *reaction = reaction_new(REACT_FINALLY);
        reaction->on_fulfilled = callback;
        reaction->target = derived;
        promise_add_reaction(promise,reaction);
        return OBJ_VAL(derived);
    }
    *found = false;
    return NONE_VAL;
}


//                          ===================================== $PROMISE ==============================================


// resolve et reject liés à leur promesse : une méthode liée met la promesse en args[-1].
static Value bound_resolve(VM *vm, int argc, Value *args){
    promise_resolve(vm,AS_PROMISE(args[-1]),argc > 0 ? args[0] : NONE_VAL);
    return NONE_VAL;
}

static Value bound_reject(VM *vm, int argc, Value *args){
    promise_reject(vm,AS_PROMISE(args[-1]),argc > 0 ? args[0] : NONE_VAL);
    return NONE_VAL;
}

static Value bind(VM *vm, ObjPromise *promise, ObjNative *native){
    return OBJ_VAL(bound_method_new(vm,OBJ_VAL(promise),OBJ_VAL(native)));
}

/*
    new Promise(lfunc(resolve, reject) { }) : la fonction est appelée tout de
    suite. Une erreur lancée dedans rejette la promesse.
*/
Value async_promise_construct(VM *vm, int argc, Value *args){
    native_check_args(vm,"Promise",argc,1);
    if(!is_callable(args[0]))
        vm_error(vm,"`Promise` attend une fonction, pas %s",value_type_name(args[0]));

    Value *top = vm->stack_top;
    ObjPromise *promise = promise_new(vm);
    vm_push(vm,OBJ_VAL(promise));
    Value functions[2] = {bind(vm,promise,native_resolve),bind(vm,promise,native_reject)};
    vm_push(vm,functions[0]);
    vm_push(vm,functions[1]);

    Value error;
    if(!vm_try_call(vm,args[0],2,functions,&error))
        promise_reject(vm,promise,error);
    vm->stack_top = top;
    return OBJ_VAL(promise);
}

static Value Promise_resolve(VM *vm, int argc, Value *args){
    return OBJ_VAL(promise_resolved(vm,argc > 0 ? args[0] : NONE_VAL));
}

static Value Promise_reject(VM *vm, int argc, Value *args){
    ObjPromise *promise = promise_new(vm);
    promise_reject(vm,promise,argc > 0 ? args[0] : NONE_VAL);
    return OBJ_VAL(promise);
}

// Promise.withResolvers() : { promise, resolve, reject }
static Value Promise_withResolvers(VM *vm, int argc, Value *args){
    (void)args;
    native_check_args(vm,"withResolvers",argc,0);
    ObjPromise *promise = promise_new(vm);
    ObjMap *result = map_new(vm);
    map_set_name(vm,result,"promise",OBJ_VAL(promise));
    map_set_name(vm,result,"resolve",bind(vm,promise,native_resolve));
    map_set_name(vm,result,"reject",bind(vm,promise,native_reject));
    return OBJ_VAL(result);
}

/*
    Promise.all et ses cousines : l'état partagé est une liste
        [ la promesse à régler , les résultats , le nombre qui manque ]
*/
static ObjPromise *combine_target(Value state){ return AS_PROMISE(AS_LIST(state)->items[0]); }
static ObjList *combine_results(Value state){ return AS_LIST(AS_LIST(state)->items[1]); }

static bool combine_count_down(Value state){
    double left = AS_NUMBER(AS_LIST(state)->items[2]) - 1;
    AS_LIST(state)->items[2] = NUMBER_VAL(left);
    return left <= 0;
}

static void combine_all(VM *vm, Value state, int index, ObjPromise *source){
    if(source->state == PROMISE_REJECTED){
        promise_reject(vm,combine_target(state),source->value);
        return;
    }
    combine_results(state)->items[index] = source->value;
    if(combine_count_down(state))
        promise_resolve(vm,combine_target(state),OBJ_VAL(combine_results(state)));
}

static void combine_settled(VM *vm, Value state, int index, ObjPromise *source){
    bool rejected = source->state == PROMISE_REJECTED;
    ObjMap *outcome = map_new(vm);
    map_set_name(vm,outcome,"status",OBJ_VAL(string_from(vm,rejected ? "rejected" : "fulfilled")));
    map_set_name(vm,outcome,rejected ? "reason" : "value",source->value);
    combine_results(state)->items[index] = OBJ_VAL(outcome);
    if(combine_count_down(state))
        promise_resolve(vm,combine_target(state),OBJ_VAL(combine_results(state)));
}

static void combine_race(VM *vm, Value state, int index, ObjPromise *source){
    (void)index;
    if(source->state == PROMISE_REJECTED)
        promise_reject(vm,combine_target(state),source->value);
    else
        promise_resolve(vm,combine_target(state),source->value);
}

static void combine_any(VM *vm, Value state, int index, ObjPromise *source){
    if(source->state != PROMISE_REJECTED){
        promise_resolve(vm,combine_target(state),source->value);
        return;
    }
    combine_results(state)->items[index] = source->value;
    if(combine_count_down(state)){
        Value error = async_error_value(vm,"toutes les promesses ont été rejetées");
        map_set_name(vm,AS_MAP(error),"erreurs",OBJ_VAL(combine_results(state)));
        promise_reject(vm,combine_target(state),error);
    }
}

static Value combine(VM *vm, const char *name, int argc, Value *args, ReactionNative native, bool empty_resolves){
    native_check_args(vm,name,argc,1);
    native_check_type(vm,name,args[0],"list");

    ObjList *items = AS_LIST(args[0]);
    ObjPromise *target = promise_new(vm);
    ObjList *results = list_new(vm);
    for(int i = 0; i < items->count; i++)
        list_append(vm,results,NONE_VAL);

    ObjList *state = list_new(vm);
    list_append(vm,state,OBJ_VAL(target));
    list_append(vm,state,OBJ_VAL(results));
    list_append(vm,state,NUMBER_VAL(items->count));

    // Promise.race([]) ne se règle jamais, comme en JavaScript.
    if(items->count == 0){
        if(empty_resolves)
            promise_resolve(vm,target,OBJ_VAL(results));
        else if(native == combine_any)
            promise_reject(vm,target,async_error_value(vm,"toutes les promesses ont été rejetées"));
        return OBJ_VAL(target);
    }

    for(int i = 0; i < items->count; i++){
        ObjPromise *item = promise_resolved(vm,items->items[i]);
        Reaction *reaction = reaction_new(REACT_NATIVE);
        reaction->native = native;
        reaction->state = OBJ_VAL(state);
        reaction->index = i;
        promise_add_reaction(item,reaction);
    }
    return OBJ_VAL(target);
}

static Value Promise_all(VM *vm, int argc, Value *args){
    return combine(vm,"all",argc,args,combine_all,true);
}

static Value Promise_allSettled(VM *vm, int argc, Value *args){
    return combine(vm,"allSettled",argc,args,combine_settled,true);
}

static Value Promise_race(VM *vm, int argc, Value *args){
    return combine(vm,"race",argc,args,combine_race,false);
}

static Value Promise_any(VM *vm, int argc, Value *args){
    return combine(vm,"any",argc,args,combine_any,false);
}


//                          ===================================== $MINUTERIES ==============================================


static double delay_of(VM *vm, const char *name, Value value){
    native_check_type(vm,name,value,"number");
    return AS_NUMBER(value);
}

// sleep(ms) : une promesse tenue après ms millisecondes
static Value async_sleep(VM *vm, int argc, Value *args){
    native_check_args(vm,"sleep",argc,1);
    Timer *timer = timer_new(delay_of(vm,"sleep",args[0]));
    timer->promise = promise_new(vm);
    timer_insert(timer);
    return OBJ_VAL(timer->promise);
}

static Value set_timer(VM *vm, const char *name, int argc, Value *args, bool repeat){
    if(argc < 1)
        vm_error(vm,"`%s` prend au moins une fonction",name);
    if(!is_callable(args[0]))
        vm_error(vm,"`%s` attend une fonction, pas %s",name,value_type_name(args[0]));

    double delay = argc >= 2 ? delay_of(vm,name,args[1]) : 0;
    ObjList *list = list_new(vm);
    for(int i = 2; i < argc; i++)
        list_append(vm,list,args[i]);

    Timer *timer = timer_new(delay);
    timer->callback = args[0];
    timer->args = list;
    if(repeat)
        timer->interval = delay >= 1 ? delay : 1;
    timer_insert(timer);
    return NUMBER_VAL(timer->id);
}

// setTimeout(f, ms, arguments...) : l'identifiant, pour clearTimeout
static Value async_setTimeout(VM *vm, int argc, Value *args){
    return set_timer(vm,"setTimeout",argc,args,false);
}

static Value async_setInterval(VM *vm, int argc, Value *args){
    return set_timer(vm,"setInterval",argc,args,true);
}

static Value async_clearTimeout(VM *vm, int argc, Value *args){
    native_check_args(vm,"clearTimeout",argc,1);
    if(!IS_NUMBER(args[0]))
        return BOOL_VAL(false);
    for(int i = 0; i < timer_count; i++){
        if(timers[i]->id == AS_NUMBER(args[0])){
            free(timer_remove_at(i));
            return BOOL_VAL(true);
        }
    }
    return BOOL_VAL(false);
}


//                          ===================================== $TABLE ==============================================


typedef struct{
    const char *name;
    NativeFn function;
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
    {"resolve",&Promise_resolve},
    {"reject",&Promise_reject},
    {"all",&Promise_all},
    {"allSettled",&Promise_allSettled},
    {"race",&Promise_race},
    {"any",&Promise_any},
    {"withResolvers",&Promise_withResolvers},
    {NULL,NULL}
};

void async_define(VM *vm){
    for(const async_function *item = Async_List; item->name != NULL; item++)
        vm_define_builtin(vm,item->name,item->function);

    ObjMap *global = map_new(vm);
    vm->promise_global = OBJ_VAL(global);
    for(const async_function *item = Promise_List; item->name != NULL; item++)
        map_set_name(vm,global,item->name,OBJ_VAL(native_new(vm,item->name,item->function)));
    vm_define_builtin_value(vm,"Promise",OBJ_VAL(global));

    native_resolve = native_new(vm,"resolve",bound_resolve);
    native_reject = native_new(vm,"reject",bound_reject);
}

// Tout libérer à la sortie.
void async_free(VM *vm){
    (void)vm;
    Job job;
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

    for(AsyncWatch *watch = watches; watch != NULL; watch = watch->next)
        watch->active = false;
    watch_count = 0;
    watch_sweep();

    free(unhandled);
    unhandled = NULL;
    unhandled_count = unhandled_capacity = 0;
}
