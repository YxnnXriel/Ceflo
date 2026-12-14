#ifndef __STR_METHODS_H__
#define __STR_METHODS_H__

    /*
        Les méthodes de str (et `join` des listes).

        Une chaîne ne change jamais : chaque méthode retourne une nouvelle valeur.
        Les index et `length()` comptent en octets, comme `s[i]`. Les méthodes qui
        commencent par `char` (charCount, chars, charAt, charSlice), `reverse` et
        `padStart`/`padEnd` comptent en caractères UTF-8.
    */

    #include "Value.h"

    #define STR_METHOD(name) \
        value_t *name(struct VISITOR_STRUCT *visitor, ast_t *node, value_t *self, value_t **args, int argc)

    STR_METHOD(Str_upper);
    STR_METHOD(Str_lower);
    STR_METHOD(Str_trim);
    STR_METHOD(Str_trimStart);
    STR_METHOD(Str_trimEnd);
    STR_METHOD(Str_replace);
    STR_METHOD(Str_contains);
    STR_METHOD(Str_indexOf);
    STR_METHOD(Str_lastIndexOf);
    STR_METHOD(Str_count);
    STR_METHOD(Str_startsWith);
    STR_METHOD(Str_endsWith);
    STR_METHOD(Str_slice);
    STR_METHOD(Str_repeat);
    STR_METHOD(Str_reverse);
    STR_METHOD(Str_padStart);
    STR_METHOD(Str_padEnd);
    STR_METHOD(Str_isEmpty);
    STR_METHOD(Str_charCount);
    STR_METHOD(Str_chars);
    STR_METHOD(Str_charAt);
    STR_METHOD(Str_charSlice);

    STR_METHOD(List_join);

#endif
