#include <string.h>

#include "include/text.h"

//                          ===================================== $UTF-8 ==================================================


int utf8_size(const char *text, int remaining){
    const unsigned char *s = (const unsigned char*)text;
    int size;
    if(s[0] < 0x80)
        return 1;
    else if(s[0] >= 0xC2 && s[0] <= 0xDF)
        size = 2;
    else if(s[0] >= 0xE0 && s[0] <= 0xEF)
        size = 3;
    else if(s[0] >= 0xF0 && s[0] <= 0xF4)
        size = 4;
    else
        return 1;

    if(size > remaining)
        return 1;
    for(int i = 1; i < size; i++){
        if((s[i] & 0xC0) != 0x80)
            return 1;
    }
    return size;
}

int utf8_count(const char *text, int size){
    int count = 0;
    for(int i = 0; i < size; i += utf8_size(text + i,size - i))
        count += 1;
    return count;
}

int utf8_offset(const char *text, int size, int nth){
    int i = 0;
    for(; i < size && nth > 0; nth--)
        i += utf8_size(text + i,size - i);
    return i;
}


//                          ===================================== $CASSE ==================================================


// Tous les caractères qui changent ici s'écrivent sur 1 octet (ASCII) ou sur 2.
static int case_map(int c, bool upper){
    if(c < 0x80){
        if(upper && c >= 'a' && c <= 'z') return c - 32;
        if(!upper && c >= 'A' && c <= 'Z') return c + 32;
        return c;
    }
    if(upper){
        if(c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 0x20;   // à...þ, sauf ÷
        if(c == 0xFF) return 0x178;                                 // ÿ
        if(c == 0x3C2) return 0x3A3;                                // ς
        if(c >= 0x3B1 && c <= 0x3C9) return c - 0x20;               // grec
        if(c >= 0x430 && c <= 0x44F) return c - 0x20;               // cyrillique
        if(c >= 0x450 && c <= 0x45F) return c - 0x50;               // ё...џ
    }else{
        if(c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 0x20;   // À...Þ, sauf ×
        if(c == 0x178) return 0xFF;
        if(c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 0x20;
        if(c >= 0x410 && c <= 0x42F) return c + 0x20;
        if(c >= 0x400 && c <= 0x40F) return c + 0x50;
    }

    // Latin étendu (ā, ł, œ, ž...) : majuscules et minuscules alternent.
    bool even_upper = (c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177);
    bool odd_upper = (c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E);
    if(even_upper || odd_upper){
        bool is_upper = (c % 2 == 0) == even_upper;
        if(upper && !is_upper) return c - 1;
        if(!upper && is_upper) return c + 1;
    }
    return c;
}

void text_change_case(char *text, int size, bool upper){
    unsigned char *s = (unsigned char*)text;
    for(int i = 0; i < size; ){
        int length = utf8_size(text + i,size - i);
        if(length == 1 && s[i] < 0x80){
            s[i] = (unsigned char)case_map(s[i],upper);
        }else if(length == 2){
            int mapped = case_map(((s[i] & 0x1F) << 6) | (s[i + 1] & 0x3F),upper);
            s[i] = (unsigned char)(0xC0 | (mapped >> 6));
            s[i + 1] = (unsigned char)(0x80 | (mapped & 0x3F));
        }
        i += length;
    }
}

void text_reverse(const char *text, int size, char *out){
    for(int i = 0; i < size; ){
        int length = utf8_size(text + i,size - i);
        memcpy(out + size - i - length,text + i,(size_t)length);
        i += length;
    }
}


//                          ===================================== $RECHERCHE ==============================================


int text_find(const char *text, int size, const char *needle, int needle_size, int from){
    if(from < 0)
        from = 0;
    for(int i = from; i + needle_size <= size; i++){
        if(memcmp(text + i,needle,(size_t)needle_size) == 0)
            return i;
    }
    return -1;
}

int text_find_last(const char *text, int size, const char *needle, int needle_size){
    for(int i = size - needle_size; i >= 0; i--){
        if(memcmp(text + i,needle,(size_t)needle_size) == 0)
            return i;
    }
    return -1;
}

int text_count(const char *text, int size, const char *needle, int needle_size){
    int count = 0, found, start = 0;
    while((found = text_find(text,size,needle,needle_size,start)) != -1){
        count += 1;
        start = found + needle_size;
    }
    return count;
}


//                          ===================================== $DECOUPAGE ==============================================


int text_clamp(int index, int size){
    long long position = index;
    if(position < 0)
        position += size;
    if(position < 0)
        return 0;
    if(position > size)
        return size;
    return (int)position;
}

static bool is_space(char c){
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

void text_trim(const char *text, int size, bool start, bool end, int *first, int *last){
    *first = 0;
    *last = size;
    while(start && *first < *last && is_space(text[*first]))
        *first += 1;
    while(end && *last > *first && is_space(text[*last - 1]))
        *last -= 1;
}

void text_replace(buffer_t *buffer, const char *text, int size, const char *old, int old_size,
                  const char *new, int new_size, int limit){
    int start = 0, done = 0, found;
    while(done < limit && (found = text_find(text,size,old,old_size,start)) != -1){
        Buffer_Append(buffer,text + start,(size_t)(found - start));
        Buffer_Append(buffer,new,(size_t)new_size);
        start = found + old_size;
        done += 1;
    }
    Buffer_Append(buffer,text + start,(size_t)(size - start));
}

void text_fill(buffer_t *buffer, const char *fill, int fill_size, int missing){
    int fill_count = utf8_count(fill,fill_size);
    for(; missing >= fill_count; missing -= fill_count)
        Buffer_Append(buffer,fill,(size_t)fill_size);
    Buffer_Append(buffer,fill,(size_t)utf8_offset(fill,fill_size,missing));
}
