/**
 * @file methods.h
 * @brief les méthodes de str ajoutées dans natives/strings.c, et `join` des listes.
 *
 * [NOTE]
 *      Une chaîne ne change jamais : chaque méthode retourne une nouvelle valeur.
 *      Les index et `length()` comptent en octets, comme `s[i]`. charCount, chars,
 *      charAt, charSlice, reverse, padStart et padEnd comptent en caractères UTF-8.
 *      Le travail sur le texte est dans src/text.c, commun avec Ceflo_ref.
 */

#ifndef __VM_METHODS_H__
#define __VM_METHODS_H__

    #include "vm.h"

    #define VM_METHOD(name) Value name(VM *vm, Value self, int argc, Value *args)

    VM_METHOD(method_str_upper);
    VM_METHOD(method_str_lower);
    VM_METHOD(method_str_trim);
    VM_METHOD(method_str_trimStart);
    VM_METHOD(method_str_trimEnd);
    VM_METHOD(method_str_replace);
    VM_METHOD(method_str_contains);
    VM_METHOD(method_str_indexOf);
    VM_METHOD(method_str_lastIndexOf);
    VM_METHOD(method_str_count);
    VM_METHOD(method_str_startsWith);
    VM_METHOD(method_str_endsWith);
    VM_METHOD(method_str_slice);
    VM_METHOD(method_str_repeat);
    VM_METHOD(method_str_reverse);
    VM_METHOD(method_str_padStart);
    VM_METHOD(method_str_padEnd);
    VM_METHOD(method_str_isEmpty);
    VM_METHOD(method_str_charCount);
    VM_METHOD(method_str_chars);
    VM_METHOD(method_str_charAt);
    VM_METHOD(method_str_charSlice);

    VM_METHOD(method_list_join);

#endif
