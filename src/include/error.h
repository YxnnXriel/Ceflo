#ifndef __ERROR_H__
#define __ERROR_H__

    #include <stdarg.h>
    #include <setjmp.h>

    struct AST_STRUCT;
    struct VALUE_STRUCT;
    struct VISITOR_STRUCT;

    // Enregistre un texte source pour pouvoir l'afficher dans les erreurs.
    // Le module devient propriétaire de `code`. Retourne un nom de fichier stable.
    const char *error_add_source(const char *name, char *code);
    void error_free_sources(void);

    // Une erreur de syntaxe affiche l'erreur et arrête toujours le programme.
    _Noreturn void error_syntax(const char *file, int line, int colone, const char *format, ...)
        __attribute__((format(printf,4,5)));

    // Affiche « titre: message » et la ligne fautive, sans arrêter le programme.
    void error_print_header(const char *title, const char *file, int line, int colone, const char *message);
    // Le nom de fichier que garde le module pour `name`, ou NULL.
    const char *error_known_file(const char *name);

    /*
        Les erreurs d'exécution se rattrapent avec `try { } catch e { }`.

        Chaque `try` pose un cadre : un erreur lancée plus bas revient directement à
        ce cadre avec longjmp. Sans cadre, l'erreur est affichée et le programme
        s'arrête, comme avant. Chaque fibre (async.c) a sa propre pile de cadres.
        Ces cadres sont ceux de l'ancien interpréteur (try.c) : la machine
        virtuelle a sa propre table de handlers (src/vm/vm.c).

        Une erreur du programme, comme une division par zéro, devient un map :
            { message: "division par zéro", fichier: "a.cf", ligne: 3, colonne: 9 }
        `throw valeur` lance la valeur telle quelle.
    */
    typedef struct ERROR_HOLD error_hold_t;

    typedef struct TRY_FRAME{
        jmp_buf jump;
        struct TRY_FRAME *previous;
        struct VALUE_STRUCT *error;     // la valeur reçue, après le longjmp
        error_hold_t *holds;            // la mémoire C à rendre si une erreur traverse ce cadre
    }try_frame_t;

    extern try_frame_t *error_try_current;

    // error_try_push(&frame); if(setjmp(frame.jump) == 0){ ...; error_try_pop(&frame); } else { frame.error }
    void error_try_push(try_frame_t *frame);
    void error_try_pop(try_frame_t *frame);

    /*
        Du code C qui garde de la mémoire pendant qu'il appelle du code CeFlo la confie
        au cadre courant : si une erreur saute par-dessus, `release(pointer)` est appelé.
        error_drop la reprend quand tout s'est bien passé.
    */
    void error_hold(void *pointer, void (*release)(void *pointer));
    void error_drop(void *pointer);
    void error_release_buffer(void *buffer);     // pour un buffer_t*

    // Lance une valeur : vers le `try` le plus proche, ou affiche-la et arrête le programme.
    _Noreturn void error_throw(struct VISITOR_STRUCT *visitor, const struct AST_STRUCT *node, struct VALUE_STRUCT *value);
    // Affiche une erreur qui n'a pas été rattrapée et arrête le programme.
    _Noreturn void error_fatal_value(struct VISITOR_STRUCT *visitor, const struct AST_STRUCT *node, struct VALUE_STRUCT *value, const char *prefix);

    // Une erreur du programme : rattrapable par `try` dans l'ancien interpréteur.
    // Dans la machine virtuelle, elle sert aux erreurs de compilation et arrête le programme.
    _Noreturn void visitor_error(const struct AST_STRUCT *node, const char *format, ...)
        __attribute__((format(printf,2,3)));
    // La même, avec une va_list : la machine virtuelle s'en sert pour situer ses erreurs.
    _Noreturn void error_node_v(const struct AST_STRUCT *node, const char *format, va_list args)
        __attribute__((format(printf,2,0)));

#endif
