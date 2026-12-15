/**
 * @file async.h
 * @brief les blocs try, les fibres et les promesses de la VM.
 *
 * [NOTE]
 *      Un bloc try, un appel protégé depuis le C et une fibre sont trois sortes
 *      de Handler, empilés dans vm->handlers. Une erreur va au dernier : un
 *      bloc try reprend à son `catch`, un appel protégé retourne false, une
 *      fibre rejette sa promesse.
 *
 *      Une fibre est l'exécution d'une fonction async. Elle tourne sur la pile
 *      de la VM, comme n'importe quel appel. À un `await`, ses CallFrame, ses
 *      valeurs, ses blocs try et ses variables capturées encore ouvertes sont
 *      copiés à part, puis retirés de la pile : l'appelant reçoit la promesse
 *      et continue. Quand la promesse attendue est réglée, la boucle recopie
 *      tout en haut de la pile et reprend la fibre juste après son `await`.
 *
 *      Une fibre ne se suspend que si rien de C ne la sépare de son début : un
 *      `await` dans un __str__ ou dans une fonction appelée par une native
 *      (vm_call) fait tourner la boucle sur place jusqu'au règlement, comme un
 *      `await` du programme principal.
 */

#ifndef __VM_ASYNC_H__
#define __VM_ASYNC_H__

    #include "vm.h"

    typedef enum{
        HANDLER_TRY,        // un bloc try du bytecode
        HANDLER_C,          // vm_try_call
        HANDLER_FIBER,      // le début d'une fibre
    }HandlerKind;

    typedef struct Handler{
        HandlerKind kind;
        int frame_count;        // les CallFrame à garder
        int stack_index;        // la pile revient à vm->stack + stack_index
        uint8_t *catch_ip;      // HANDLER_TRY : où reprendre
        int run_depth;          // le vm_run qui reprend (HANDLER_TRY, HANDLER_FIBER)
        int root_count;
        int hold_count;
        sigjmp_buf *jump;       // HANDLER_C
        struct Fiber *fiber;    // HANDLER_FIBER
    }Handler;

    typedef struct Hold{
        void (*release)(VM *vm, void *pointer);
        void *pointer;
    }Hold;

    typedef enum{
        FIBER_ASYNC,        // le corps d'une fonction async : OP_RETURN_ASYNC règle la promesse
        FIBER_CALL,         // un appel lancé par la boucle (then, setTimeout...) : son retour règle la promesse
    }FiberKind;

    typedef enum{
        FIBER_RUNNING,
        FIBER_SUSPENDED,
        FIBER_DONE,
    }FiberState;

    // Un CallFrame mis de côté : slots devient une position dans les valeurs gardées.
    typedef struct{
        ObjClosure *closure;
        uint8_t *ip;
        int slot;
    }SavedFrame;

    typedef struct Fiber{
        FiberKind kind;
        FiberState state;
        ObjPromise *promise;
        struct Fiber *parent;       // la fibre qui tournait quand celle-ci a démarré ou repris
        int handler;                // la place de son HANDLER_FIBER dans vm->handlers
        bool held;                  // un appel C attend sa fin : c'est lui qui la libère

        // Suspendue : ce qui a quitté la pile de la VM.
        SavedFrame *frames;
        int frame_count;
        Value *values;
        int value_count;
        Handler *handlers;          // ses blocs try ouverts
        int handler_count;
        ObjUpvalue *upvalues;       // ouvertes, elles pointent dans `values`

        struct Fiber *previous_all;
        struct Fiber *next_all;
    }Fiber;

    // ======== vm.c ========

    // Appelle `function` dans une nouvelle fibre (FIBER_CALL) : `target` (ou une nouvelle
    // promesse si NULL) est réglée avec son résultat. Retourne cette promesse.
    ObjPromise *vm_spawn(VM *vm, Value function, int argc, Value *args, ObjPromise *target);
    // La promesse attendue par `fiber` est réglée : reprend la fibre jusqu'à son prochain await.
    void vm_fiber_resume(VM *vm, Fiber *fiber, ObjPromise *awaited);
    void vm_mark_fibers(VM *vm);
    void vm_free_fibers(VM *vm);

    // ======== natives/async.c ========

    void promise_resolve(VM *vm, ObjPromise *promise, Value value);
    void promise_reject(VM *vm, ObjPromise *promise, Value reason);
    // La valeur si c'est déjà une promesse, sinon une promesse tenue avec elle.
    ObjPromise *promise_resolved(VM *vm, Value value);
    // `native(vm, state, 0, promise)` sera appelée quand `promise` sera réglée (state est gardée en vie).
    typedef void (*ReactionNative)(VM *vm, Value state, int index, ObjPromise *source);
    void promise_on_settle(VM *vm, ObjPromise *promise, ReactionNative native, Value state);
    // `fiber` reprendra quand `promise` sera réglée.
    void promise_wake_fiber(VM *vm, ObjPromise *promise, Fiber *fiber);

    // `await` hors d'une fibre : fait tourner la boucle jusqu'au règlement.
    Value async_await_here(VM *vm, Value value);
    // La fin du programme : tant que des minuteries ou des fibres attendent.
    void async_run(VM *vm);

    // promesse.state, promesse.then(...)
    Value async_promise_field(VM *vm, ObjPromise *promise, ObjString *name);
    Value async_promise_method(VM *vm, ObjPromise *promise, ObjString *name, int argc, Value *args, bool *found);
    // new Promise(lfunc(resolve, reject) { })
    Value async_promise_construct(VM *vm, int argc, Value *args);
    void async_print_promise(VM *vm, struct STRUCT_BUFFER *buffer, ObjPromise *promise);

    // Une surveillance de descripteur pour la boucle (os.run_async) : `callback` est
    // appelé quand fd est prêt ; `release` libère `data` à la fin ; `keep` reste en vie.
    typedef struct AsyncWatch AsyncWatch;
    typedef void (*AsyncWatchFn)(VM *vm, AsyncWatch *watch, void *data, short revents);
    AsyncWatch *async_watch(int fd, short events, AsyncWatchFn callback, void *data, void (*release)(void *data), Value keep);
    // Change les événements attendus. Après `timeout` ms (>= 0) sans événement, callback reçoit
    // revents 0, une seule fois. timeout < 0 : pas de délai.
    void async_watch_set(AsyncWatch *watch, short events, double timeout);
    void async_unwatch(AsyncWatch *watch);

    void async_define(VM *vm);
    void async_mark(VM *vm);
    void async_blacken_promise(VM *vm, ObjPromise *promise);
    void async_free_promise(ObjPromise *promise);
    void async_free(VM *vm);

#endif
