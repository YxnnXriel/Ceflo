#ifndef __TEXT_H__
#define __TEXT_H__

    /*
        Le travail sur le texte des méthodes de str, commun à la VM et à
        l'interpréteur de référence. Rien ici ne connaît les valeurs de CeFlo :
        seulement des octets et leur nombre.

        Un caractère est un caractère UTF-8. Un octet qui ne forme pas un
        caractère valide compte pour un caractère à lui seul.
    */

    #include <stdbool.h>

    #include "str.h"

    // Le nombre d'octets du caractère qui commence en `text` (1 à 4).
    int utf8_size(const char *text, int remaining);
    // Le nombre de caractères.
    int utf8_count(const char *text, int size);
    // La position en octets du caractère numéro `nth`, ou `size` s'il n'existe pas.
    int utf8_offset(const char *text, int size, int nth);

    // Majuscules ou minuscules : ASCII, latin (é, œ, ā...), grec et cyrillique.
    // Le texte garde toujours le même nombre d'octets.
    void text_change_case(char *text, int size, bool upper);
    // À l'envers, caractère par caractère. `out` reçoit `size` octets.
    void text_reverse(const char *text, int size, char *out);

    // Première position de `needle` à partir de `from` (0 si négatif), ou -1.
    int text_find(const char *text, int size, const char *needle, int needle_size, int from);
    // Dernière position de `needle`, ou -1.
    int text_find_last(const char *text, int size, const char *needle, int needle_size);
    // Le nombre d'apparitions, sans chevauchement. `needle` ne doit pas être vide.
    int text_count(const char *text, int size, const char *needle, int needle_size);

    // Comme en Python : un index négatif compte depuis la fin, et tout est ramené dans [0, size].
    int text_clamp(int index, int size);
    // Les bornes du texte sans ses espaces au début et/ou à la fin.
    void text_trim(const char *text, int size, bool start, bool end, int *first, int *last);

    // Ajoute `text` à `buffer` en remplaçant au plus `limit` fois `old` (non vide) par `new`.
    void text_replace(buffer_t *buffer, const char *text, int size, const char *old, int old_size,
                      const char *new, int new_size, int limit);
    // Ajoute `missing` caractères pris dans `fill` (non vide), répété autant qu'il faut.
    void text_fill(buffer_t *buffer, const char *fill, int fill_size, int missing);

#endif
