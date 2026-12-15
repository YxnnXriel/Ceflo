#ifndef __STR_METHODS_H__
#define __STR_METHODS_H__

    /*
        Les méthodes de str (et `join` des listes).

        Une chaîne ne change jamais : chaque méthode retourne une nouvelle valeur.
        Les index et `length()` comptent en octets, comme `s[i]`. Les méthodes qui
        commencent par `char` (char_count, chars, char_at, char_slice), `reverse` et
        `pad_start`/`pad_end` comptent en caractères UTF-8.
    */

    #include "Value.h"

    #define STR_METHOD(name) \
        value_t *name(struct VISITOR_STRUCT *visitor, ast_t *node, value_t *self, value_t **args, int argc)

    STR_METHOD(Str_upper);
    STR_METHOD(Str_lower);
    STR_METHOD(Str_trim);
    STR_METHOD(Str_trim_start);
    STR_METHOD(Str_trim_end);
    STR_METHOD(Str_replace);
    STR_METHOD(Str_contains);
    STR_METHOD(Str_index_of);
    STR_METHOD(Str_last_index_of);
    STR_METHOD(Str_count);
    STR_METHOD(Str_starts_with);
    STR_METHOD(Str_ends_with);
    STR_METHOD(Str_slice);
    STR_METHOD(Str_repeat);
    STR_METHOD(Str_reverse);
    STR_METHOD(Str_pad_start);
    STR_METHOD(Str_pad_end);
    STR_METHOD(Str_is_empty);
    STR_METHOD(Str_char_count);
    STR_METHOD(Str_chars);
    STR_METHOD(Str_char_at);
    STR_METHOD(Str_char_slice);

    STR_METHOD(List_join);

#endif
