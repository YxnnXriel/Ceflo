#ifndef __MODULES_H__
#define __MODULES_H__

    #include "visitor.h"

    /*
        Les modules compilés dans l'interpréteur : `from os import [lire]` ou `import json`.
        Un fichier du même nom trouvé par le chemin passe avant eux.
    */
    typedef struct{
        const char *path;       // "os.cf" : le chemin que donne `from os import`
        void (*define)(visitor_t *visitor, scope_t *scope);
    }standard_module_t;

    const standard_module_t *modules_find(const char *path);

    // Range une liste de fonctions natives dans une portée.
    typedef struct{
        const char *name;
        ceflo_func_t func;
    }module_function_t;

    void modules_define_functions(scope_t *scope, const module_function_t *functions);

    // Les modules
    void json_define_all(visitor_t *visitor, scope_t *scope);
    void http_define_all(visitor_t *visitor, scope_t *scope);
    void math_define_all(visitor_t *visitor, scope_t *scope);
    void time_define_all(visitor_t *visitor, scope_t *scope);

    // JSON depuis le C : http s'en sert pour ses réponses.
    value_t *json_parse_text(ast_t *node, const char *text, int lenght);
    void json_write(visitor_t *visitor, ast_t *node, buffer_t *buffer, value_t *value, const char *indent);

#endif
