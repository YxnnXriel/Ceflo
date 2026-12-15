/**
 * @file natives.h
 * @brief tout ce qui est écrit en C et visible depuis CeFlo : les builtins,
 *        les méthodes de list, map, str et enum, les conversions @type(),
 *        les modules `os` et `console`, et les bibliothèques .so.
 */

#ifndef __VM_NATIVES_H__
#define __VM_NATIVES_H__

    #include "vm.h"

    // println, print, input, nextInt, exit, format, printf et argv.
    void natives_define_core(VM *vm, int argc, char **argv);

    // Les modules compilés dans l'interpréteur : `from os import [read]`.
    // Retourne NULL si `name` (os, console, json, http, math, time) n'en est pas un.
    ObjModule *natives_standard_module(VM *vm, const char *name);

    // Une fonction d'un module natif. Chaque table se termine par {NULL,NULL}.
    typedef struct NATIVE_FUNCTION{
        const char *name;
        NativeFn function;
    }native_function;

    // Range une valeur dans un module natif : `math.PI` est une constante.
    void natives_module_set(VM *vm, ObjModule *module, const char *name, Value value, bool is_const);

    // Les tables des modules (natives/*.c), et ce que chacun range en plus.
    extern const native_function Os_List[];
    extern const native_function Console_List[];
    extern const native_function Math_List[];
    extern const native_function Time_List[];
    extern const native_function Json_List[];
    extern const native_function Http_List[];
    void math_define_constants(VM *vm, ObjModule *module);
    void http_define(VM *vm, ObjModule *module);

    // JSON depuis le C : http s'en sert pour ses corps. Une erreur passe par vm_error.
    Value json_parse_text(VM *vm, const char *text, int length);
    void json_write(VM *vm, struct STRUCT_BUFFER *buffer, Value value, const char *indent);

    // `liste.append(x)`, `texte.split(",")`, `Couleur.values()`...
    // `found` reste false si ce type n'a pas cette méthode.
    Value natives_call_method(VM *vm, Value receiver, ObjString *name, int argc, Value *args, bool *found);
    // La méthode elle-même, pour le cache des OP_INVOKE. NULL si ce type ne l'a pas.
    NativeMethod natives_find_method(Value receiver, ObjString *name);

    // Les types écrits avec `::`. TYPE_NAMED est cherché dans les globales de `module`.
    bool typer_check(VM *vm, ObjModule *module, Value value, TypeRef *type);
    // La valeur d'une variable déclarée sans `=` : `var a::int` vaut 0.
    Value typer_default(VM *vm, ObjModule *module, TypeRef *type);
    // `@int(x)`, `@str(x)`, `@Point(1, 2)`, `@Couleur("ROUGE")`...
    Value typer_type_call(VM *vm, ObjModule *module, ObjString *type_name, int argc, Value *args);
    // Le TypeKind d'un nom de type écrit dans le code ("int", "str", "Point"...).
    TypeKind typer_kind(const char *type_name);

    // `from @"lib/file/libfile.so" import [file_fopen]` : la fonction C de ce nom.
    Value natives_load_library(VM *vm, const char *path, ObjString *name);
    // Ferme les bibliothèques à la fin du programme.
    void natives_free(VM *vm);

#endif
