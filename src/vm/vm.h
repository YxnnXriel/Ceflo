/**
 * @file vm.h
 * @brief la machine virtuelle : elle exécute le bytecode.
 *
 * [NOTE]
 *      Une seule pile de valeurs sert à tous les appels. Chaque appel a son
 *      CallFrame : la fonction qui tourne, où elle en est (ip), et où
 *      commencent ses variables dans la pile (slots). La case slots[0] est la
 *      fonction appelée elle-même, ou `self` dans une méthode ; les paramètres
 *      suivent, puis les variables locales.
 *
 *      Une erreur (vm_error, throw) saute au bloc try ouvert le plus proche,
 *      ou rejette la promesse de la fibre en cours ; sans l'un ni l'autre,
 *      elle affiche son message et arrête le programme. Le saut traverse le C
 *      (longjmp) : une fonction native n'a donc jamais à vérifier si l'appel
 *      qu'elle fait a réussi. Ce qu'elle doit rendre en cas d'erreur (un
 *      tampon, une marque) se confie à vm_hold.
 */

#ifndef __VM_VM_H__
#define __VM_VM_H__

    #include <setjmp.h>

    #include "object.h"

    // Autant d'appels imbriqués que l'ancien interpréteur. La pile est réservée
    // une fois (64 Mo) : le système ne donne la mémoire qu'aux pages touchées.
    #define FRAMES_MAX 100000
    #define STACK_MAX (1 << 22)

    typedef struct{
        ObjClosure *closure;
        uint8_t *ip;
        Value *slots;
    }CallFrame;

    typedef struct VM{
        CallFrame *frames;          // FRAMES_MAX cases, allouées par vm_init
        int frame_count;

        Value *stack;               // STACK_MAX cases
        Value *stack_top;

        ObjUpvalue *open_upvalues;  // les variables capturées encore sur la pile

        Table strings;              // toutes les chaînes internées (le GC les retire)
        // Les derniers textes courts créés pendant l'exécution, rangés par hash :
        // le même texte redonne la même chaîne, sans la table ni une allocation.
        #define STRING_CACHE_SIZE 4096
        ObjString *string_cache[STRING_CACHE_SIZE];
        Table builtins;             // println, print, input, argv... visibles partout
        Table modules;              // chemin -> ObjModule : un fichier ne s'exécute qu'une fois
        Table native_modules;       // `os`, `console` : nom -> ObjModule déjà rempli

        // Le garbage collector (memory.h)
        Obj *objects;
        size_t bytes_allocated;
        size_t next_gc;
        Obj **gray_stack;
        int gray_count;
        int gray_capacity;
        // Les valeurs qu'une native garde pendant qu'elle rappelle du CeFlo (vm_call).
        Value *roots[64];
        int root_count;

        // Les noms que la VM compare souvent : "__init__", "self", "main"...
        ObjString *name_init;
        ObjString *name_str;
        ObjString *name_cast;
        ObjString *name_main;

        // Les erreurs rattrapables (vm.c) : un bloc try, un appel protégé depuis le C, une fibre.
        struct Handler *handlers;
        int handler_count;
        int handler_capacity;
        sigjmp_buf **run_jumps;     // le point de reprise de chaque vm_run en cours, par profondeur
        int run_depth;
        int run_capacity;
        Value thrown;               // l'erreur en route vers son bloc try
        struct Hold *holds;
        int hold_count;
        int hold_capacity;

        // L'asynchrone (async.h)
        struct Fiber *fiber;        // la fibre qui tourne ; NULL : le programme principal
        struct Fiber *fibers;       // toutes les fibres vivantes, pour le GC
        int fiber_depth;            // les fibres démarrées l'une dans l'autre en ce moment
        Value promise_global;       // le map `Promise`
        // Augmente quand une structure reçoit une méthode : les caches des
        // OP_INVOKE (chunk.h) qui retiennent une méthode d'instance se vident.
        uint32_t method_epoch;

        bool disassemble;           // `ceflo --dis` : affiche le bytecode avant de l'exécuter
    }VM;

    void vm_init(VM *vm, int argc, char **argv);
    void vm_free(VM *vm);

    // Exécute un fichier, puis son `main` s'il en a un. Retourne le code de sortie.
    // Comme en C, argv[0] est le nom du script.
    int vm_run_file(VM *vm, const char *path);

    // Appelle une fonction CeFlo ou native depuis du C, et attend son résultat.
    // Les arguments sont copiés : `args` peut être n'importe où.
    Value vm_call(VM *vm, Value function, int argc, Value *args);

    // `new S(args)` et `@S(args)` : crée l'objet, initialise ses attributs, appelle __init__.
    Value vm_new_instance(VM *vm, ObjStruct *structure, int argc, Value *args);

    // L'erreur à la position de l'instruction en cours : elle devient un map
    // { message, fichier, ligne, colonne } et part vers le bloc try le plus proche.
    // Sans bloc try ni fibre, elle s'affiche et arrête le programme.
    _Noreturn void vm_error(VM *vm, const char *format, ...) __attribute__((format(printf,2,3)));
    // Même chose, située sur `node`.
    _Noreturn void vm_error_at(VM *vm, ast_t *node, const char *format, ...) __attribute__((format(printf,3,4)));
    // La valeur d'une erreur, sans la lancer : { message, fichier, ligne, colonne } (node peut être NULL).
    Value vm_error_value(VM *vm, ast_t *node, const char *format, ...) __attribute__((format(printf,3,4)));
    // `throw valeur` : la valeur part telle quelle.
    _Noreturn void vm_throw(VM *vm, Value value);
    // Affiche une erreur lancée que personne n'a rattrapée, puis arrête le programme.
    _Noreturn void vm_fatal_value(VM *vm, ast_t *node, Value value);
    // Appelle `function` ; une erreur lancée pendant l'appel est rendue dans *result (false).
    bool vm_try_call(VM *vm, Value function, int argc, Value *args, Value *result);

    // Ce qu'une native doit rendre si une erreur traverse son appel à vm_call :
    //      vm_hold(vm,release,&tampon); ... vm_call(...) ...; vm_drop(vm);
    void vm_hold(VM *vm, void (*release)(VM *vm, void *pointer), void *pointer);
    void vm_drop(VM *vm);
    // Le noeud de l'AST de l'instruction en cours (NULL hors exécution).
    ast_t *vm_current_node(VM *vm);

    static inline void vm_push(VM *vm, Value value){ *vm->stack_top++ = value; }
    static inline Value vm_pop(VM *vm){ return *--vm->stack_top; }
    static inline Value vm_peek(VM *vm, int distance){ return vm->stack_top[-1 - distance]; }

    // Une native qui appelle vm_call protège ainsi ses valeurs pendant l'appel :
    //      vm_protect(vm,&liste); ... vm_call(...) ...; vm_unprotect(vm,1);
    void vm_protect(VM *vm, Value *value);
    void vm_unprotect(VM *vm, int count);

    // Les règles des opérateurs quand les deux côtés ne sont pas des nombres :
    // "a" + 1, [1] + [2], "ab" * 3, comparaison de textes... (src/value_expr.c)
    Value vm_binary(VM *vm, OpCode op, Value a, Value b);

    // Le texte d'une valeur, tel que println l'affiche. Appelle __str__ si besoin.
    ObjString *vm_to_string(VM *vm, Value value);
    // Ajoute à `buffer` le texte de la valeur, comme vm_to_string, sans créer de chaîne.
    struct STRUCT_BUFFER;
    void vm_value_to_buffer(VM *vm, struct STRUCT_BUFFER *buffer, Value value);

    // Ajoute un builtin : visible dans tous les fichiers.
    void vm_define_builtin(VM *vm, const char *name, NativeFn function);
    void vm_define_builtin_value(VM *vm, const char *name, Value value);

#endif
