/**
 * @file methods.h
 * @brief les méthodes de str ajoutées dans natives/strings.c, et `join` des listes.
 *
 * [NOTE]
 *      Une chaîne ne change jamais : chaque méthode retourne une nouvelle valeur.
 *      Les index et `length()` comptent en octets, comme `s[i]`. char_count, chars,
 *      char_at, char_slice, reverse, pad_start et pad_end comptent en caractères UTF-8.
 *      Le travail sur le texte est dans src/text.c, commun avec Ceflo_ref.
 */

#ifndef __VM_METHODS_H__
#define __VM_METHODS_H__

    #include "vm.h"

    #define VM_METHOD(name) Value name(VM *vm, Value self, int argc, Value *args)

    VM_METHOD(method_str_upper);
    VM_METHOD(method_str_lower);
    VM_METHOD(method_str_trim);
    VM_METHOD(method_str_trim_start);
    VM_METHOD(method_str_trim_end);
    VM_METHOD(method_str_replace);
    VM_METHOD(method_str_contains);
    VM_METHOD(method_str_index_of);
    VM_METHOD(method_str_last_index_of);
    VM_METHOD(method_str_count);
    VM_METHOD(method_str_starts_with);
    VM_METHOD(method_str_ends_with);
    VM_METHOD(method_str_slice);
    VM_METHOD(method_str_repeat);
    VM_METHOD(method_str_reverse);
    VM_METHOD(method_str_pad_start);
    VM_METHOD(method_str_pad_end);
    VM_METHOD(method_str_is_empty);
    VM_METHOD(method_str_char_count);
    VM_METHOD(method_str_chars);
    VM_METHOD(method_str_char_at);
    VM_METHOD(method_str_char_slice);

    VM_METHOD(method_list_join);

#endif
