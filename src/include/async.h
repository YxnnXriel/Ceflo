/**
 * @file async.h
 * @brief l'asynchrone de CeFlo : fibres, promesses et boucle d'événements
 *
 *      async func f() { }      l'appel retourne une promesse, le corps tourne dans une fibre
 *      await valeur            attend la promesse sans bloquer les autres fibres
 *
 * Une fibre est une pile C à part : `await` y suspend toute la récursion du visitor,
 * au milieu d'une expression s'il le faut, et la boucle la reprend plus tard.
 * Le programme principal n'est pas une fibre : un `await` y fait tourner la boucle
 * jusqu'à ce que la promesse soit réglée.
 *
 * Tout s'exécute sur un seul thread : deux fibres ne tournent jamais en même temps.
 * Une fibre ne laisse la main qu'à un `await`.
 */

#ifndef __ASYNC_H__
#define __ASYNC_H__

    #include "visitor.h"

    extern const native_class_t promise_class;

    // Les promesses vues depuis le C
    value_t *promise_new(void);
    bool promise_is(value_t *value);
    bool promise_is_pending(value_t *promise);
    void promise_resolve(value_t *promise, value_t *value);     // une promesse donnée est suivie
    void promise_reject(value_t *promise, value_t *reason);
    value_t *promise_resolved(value_t *value);
    value_t *promise_rejected(value_t *reason);

    // Appelle une fonction `async` : une nouvelle fibre commence tout de suite, jusqu'à son premier await.
    value_t *async_call(visitor_t *visitor, ast_t *node, value_t *function, value_t **args, int argc);

    // Lance une fonction CeFlo ou native dans une nouvelle fibre. Retourne sa promesse.
    value_t *async_spawn(value_t *function, value_t **args, int argc);

    // Lance une tâche écrite en C dans une nouvelle fibre. Ses erreurs sont fatales si elle ne les rattrape pas.
    typedef void (*async_job_t)(visitor_t *visitor, void *data);
    void async_spawn_job(async_job_t job, void *data);

    // await : la valeur d'une promesse tenue, ou lance la raison d'une promesse rejetée.
    value_t *async_await(visitor_t *visitor, ast_t *node, value_t *value);

    // Attend qu'un descripteur soit prêt (POLLIN, POLLOUT). Retourne les événements, 0 après timeout_ms (< 0 : jamais).
    int async_wait_fd(visitor_t *visitor, ast_t *node, int fd, short events, double timeout_ms);

    // Un descripteur surveillé en permanence, comme un serveur qui attend ses clients.
    typedef struct ASYNC_WATCH async_watch_t;
    typedef void (*async_watch_func_t)(async_watch_t *watch, void *data, short revents);
    async_watch_t *async_watch(int fd, short events, async_watch_func_t callback, void *data);
    void async_unwatch(async_watch_t *watch);

    // L'heure de la boucle, en millisecondes, qui ne recule jamais.
    double async_now(void);

    // Fait tourner la boucle tant qu'il reste quelque chose à faire.
    void async_run(void);

    // sleep, setTimeout, Promise...
    void async_define_all(scope_t *scope);
    value_t *async_promise_global(void);
    // new Promise(lfunc(resolve, reject) { })
    value_t *async_promise_construct(visitor_t *visitor, ast_t *node, value_t **args, int argc);
    void async_free(void);

#endif
