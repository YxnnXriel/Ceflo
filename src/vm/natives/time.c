/**
 * @file time.c
 * @brief le module `time` : l'heure, les dates et leur texte. Le même que src/time.c, pour la VM.
 *
 *      import time
 *      var debut = time.monotonic()
 *      println(time.iso(time.now()))                  2026-12-14T17:39:00.123Z
 *      println(time.format(time.now(), "%d/%m/%Y"))   14/12/2026
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "ceflo.h"


static double time_now_ms(void){
    struct timespec now;
    clock_gettime(CLOCK_REALTIME,&now);
    return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1e6;
}

static Value time_text(VM *vm, const char *text, size_t length){
    return OBJ_VAL(string_new(vm,text,(int)length));
}

static void time_map_set(VM *vm, ObjMap *map, const char *name, double number){
    map_set(vm,map,OBJ_VAL(string_from(vm,name)),NUMBER_VAL(number));
}

// now() : les millisecondes depuis le 1er janvier 1970 (UTC)
static Value time_now(VM *vm, int argc, Value *args){
    (void)args;
    native_check_args(vm,"now",argc,0);
    return NUMBER_VAL(floor(time_now_ms()));
}

// monotonic() : des millisecondes qui ne reculent jamais, pour mesurer une durée
static Value time_monotonic(VM *vm, int argc, Value *args){
    (void)args;
    native_check_args(vm,"monotonic",argc,0);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return NUMBER_VAL((double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1e6);
}

// L'instant donné en argument, ou maintenant. `utc` : true pour l'heure UTC.
static double time_moment(VM *vm, const char *name, Value *args, int argc, int index){
    if(argc <= index || IS_NONE(args[index]))
        return time_now_ms();
    native_check_type(vm,name,args[index],"number");
    return AS_NUMBER(args[index]);
}

static bool time_utc(VM *vm, const char *name, Value *args, int argc, int index){
    if(argc <= index)
        return false;
    native_check_type(vm,name,args[index],"bool");
    return AS_BOOL(args[index]);
}

static void time_split(double ms, bool utc, struct tm *parts){
    time_t seconds = (time_t)floor(ms / 1000.0);
    if(utc)
        gmtime_r(&seconds,parts);
    else
        localtime_r(&seconds,parts);
}

// date(ms?, utc?) : { year, month, day, hour, minute, second, ms, weekday }  (month : 1 à 12, weekday : 0 = dimanche)
static Value time_date(VM *vm, int argc, Value *args){
    if(argc > 2)
        vm_error(vm,"`date` prend au plus 2 arguments, mais en reçoit %d",argc);
    double ms = time_moment(vm,"date",args,argc,0);
    struct tm parts;
    time_split(ms,time_utc(vm,"date",args,argc,1),&parts);

    double millis = fmod(floor(ms),1000.0);
    ObjMap *date = map_new(vm);
    time_map_set(vm,date,"year",parts.tm_year + 1900);
    time_map_set(vm,date,"month",parts.tm_mon + 1);
    time_map_set(vm,date,"day",parts.tm_mday);
    time_map_set(vm,date,"hour",parts.tm_hour);
    time_map_set(vm,date,"minute",parts.tm_min);
    time_map_set(vm,date,"second",parts.tm_sec);
    time_map_set(vm,date,"ms",millis < 0 ? millis + 1000 : millis);
    time_map_set(vm,date,"weekday",parts.tm_wday);
    return OBJ_VAL(date);
}

// format(ms, "%Y-%m-%d %H:%M:%S", utc?) : comme strftime
static Value time_format(VM *vm, int argc, Value *args){
    if(argc < 2 || argc > 3)
        vm_error(vm,"`format` prend 2 ou 3 arguments, mais en reçoit %d",argc);
    double ms = time_moment(vm,"format",args,argc,0);
    native_check_type(vm,"format",args[1],"str");
    struct tm parts;
    time_split(ms,time_utc(vm,"format",args,argc,2),&parts);

    char text[512];
    size_t size = strftime(text,sizeof(text),AS_CSTRING(args[1]),&parts);
    return time_text(vm,text,size);
}

// iso(ms?) : "2026-12-14T17:39:00.123Z", toujours en UTC
static Value time_iso(VM *vm, int argc, Value *args){
    if(argc > 1)
        vm_error(vm,"`iso` prend au plus 1 argument, mais en reçoit %d",argc);
    double ms = time_moment(vm,"iso",args,argc,0);
    struct tm parts;
    time_split(ms,true,&parts);
    int millis = (int)(floor(ms) - floor(ms / 1000.0) * 1000.0);
    char text[64];
    int size = snprintf(text,sizeof(text),"%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
        parts.tm_year + 1900,parts.tm_mon + 1,parts.tm_mday,parts.tm_hour,parts.tm_min,parts.tm_sec,millis);
    return time_text(vm,text,(size_t)size);
}

// timestamp(year, month, day, hour?, minute?, second?, utc?) : les millisecondes de cette date
static Value time_timestamp(VM *vm, int argc, Value *args){
    if(argc < 3 || argc > 7)
        vm_error(vm,"`timestamp` prend de 3 à 7 arguments, mais en reçoit %d",argc);

    int fields[6] = {0,1,1,0,0,0};
    bool utc = false;
    for(int i = 0; i < argc; i++){
        if(i == 6 || IS_BOOL(args[i])){
            native_check_type(vm,"timestamp",args[i],"bool");
            utc = AS_BOOL(args[i]);
            continue;
        }
        native_check_type(vm,"timestamp",args[i],"number");
        fields[i] = (int)AS_NUMBER(args[i]);
    }

    struct tm parts = {
        .tm_year = fields[0] - 1900, .tm_mon = fields[1] - 1, .tm_mday = fields[2],
        .tm_hour = fields[3], .tm_min = fields[4], .tm_sec = fields[5], .tm_isdst = -1,
    };
    time_t seconds = utc ? timegm(&parts) : mktime(&parts);
    return NUMBER_VAL((double)seconds * 1000.0);
}

const native_function Time_List[] = {
    {"now",&time_now},
    {"monotonic",&time_monotonic},
    {"date",&time_date},
    {"format",&time_format},
    {"iso",&time_iso},
    {"timestamp",&time_timestamp},
    {NULL,NULL}
};
