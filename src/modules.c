#include <string.h>

#include "include/modules.h"
#include "include/os.h"
#include "include/console.h"

static void os_module(visitor_t *visitor, scope_t *scope){
    (void)visitor;
    os_define_all(scope);
}

static void console_module(visitor_t *visitor, scope_t *scope){
    (void)visitor;
    console_define_all(scope);
}

static const standard_module_t Standard_List[] = {
    {"os.cf",&os_module},
    {"console.cf",&console_module},
    {"json.cf",&json_define_all},
    {"http.cf",&http_define_all},
    {"math.cf",&math_define_all},
    {"time.cf",&time_define_all},
    {NULL,NULL},
};

const standard_module_t *modules_find(const char *path){
    for(const standard_module_t *module = Standard_List; module->path != NULL; module++){
        if(strcmp(module->path,path) == 0)
            return module;
    }
    return NULL;
}

void modules_define_functions(scope_t *scope, const module_function_t *functions){
    for(; functions->name != NULL; functions++)
        scope_define(scope,functions->name,makeBuiltin(functions->name,functions->func));
}
