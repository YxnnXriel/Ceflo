/**
 * @file time.c
 * @brief le module `time` : l'heure, les dates et leur texte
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

#include "include/modules.h"
#include "include/async.h"
#include "include/error.h"

static double time_now_ms(void){
    struct timespec now;
    clock_gettime(CLOCK_REALTIME,&now);
    return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1e6;
}

// now() : les millisecondes depuis le 1er janvier 1970 (UTC)
static value_t *time_now(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;(void)args;
    Value_check_args(node,"now",argc,0);
    return makeNumber(floor(time_now_ms()));
}

// monotonic() : des millisecondes qui ne reculent jamais, pour mesurer une durée
static value_t *time_monotonic(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;(void)args;
    Value_check_args(node,"monotonic",argc,0);
    return makeNumber(async_now());
}

// L'instant donné en argument, ou maintenant. `utc` : true pour l'heure UTC.
static double time_moment(ast_t *node, const char *name, value_t **args, int argc, int index){
    if(argc <= index || args[index]->type == NONE)
        return time_now_ms();
    Value_check_type(node,name,args[index],NUMBER);
    return AS_NUMBER(args[index]);
}

static bool time_utc(ast_t *node, const char *name, value_t **args, int argc, int index){
    if(argc <= index)
        return false;
    Value_check_type(node,name,args[index],BOOL);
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
static value_t *time_date(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc > 2)
        visitor_error(node,"`date` prend au plus 2 arguments, mais en reçoit %d",argc);
    double ms = time_moment(node,"date",args,argc,0);
    struct tm parts;
    time_split(ms,time_utc(node,"date",args,argc,1),&parts);

    value_t *date = makeMap();
    Value_map_set_name(date,"year",makeNumber(parts.tm_year + 1900));
    Value_map_set_name(date,"month",makeNumber(parts.tm_mon + 1));
    Value_map_set_name(date,"day",makeNumber(parts.tm_mday));
    Value_map_set_name(date,"hour",makeNumber(parts.tm_hour));
    Value_map_set_name(date,"minute",makeNumber(parts.tm_min));
    Value_map_set_name(date,"second",makeNumber(parts.tm_sec));
    Value_map_set_name(date,"ms",makeNumber(fmod(floor(ms),1000.0) < 0 ? fmod(floor(ms),1000.0) + 1000 : fmod(floor(ms),1000.0)));
    Value_map_set_name(date,"weekday",makeNumber(parts.tm_wday));
    return date;
}

// format(ms, "%Y-%m-%d %H:%M:%S", utc?) : comme strftime
static value_t *time_format(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc < 2 || argc > 3)
        visitor_error(node,"`format` prend 2 ou 3 arguments, mais en reçoit %d",argc);
    double ms = time_moment(node,"format",args,argc,0);
    Value_check_type(node,"format",args[1],STRING);
    struct tm parts;
    time_split(ms,time_utc(node,"format",args,argc,2),&parts);

    char text[512];
    size_t size = strftime(text,sizeof(text),AS_STRING(args[1])->str,&parts);
    return makeStringLenght(text,(int)size);
}

// iso(ms?) : "2026-12-14T17:39:00.123Z", toujours en UTC
static value_t *time_iso(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc > 1)
        visitor_error(node,"`iso` prend au plus 1 argument, mais en reçoit %d",argc);
    double ms = time_moment(node,"iso",args,argc,0);
    struct tm parts;
    time_split(ms,true,&parts);
    int millis = (int)(floor(ms) - floor(ms / 1000.0) * 1000.0);
    char text[64];
    snprintf(text,sizeof(text),"%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
        parts.tm_year + 1900,parts.tm_mon + 1,parts.tm_mday,parts.tm_hour,parts.tm_min,parts.tm_sec,millis);
    return makeString(text);
}

// timestamp(year, month, day, hour?, minute?, second?, utc?) : les millisecondes de cette date
static value_t *time_timestamp(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc < 3 || argc > 7)
        visitor_error(node,"`timestamp` prend de 3 à 7 arguments, mais en reçoit %d",argc);

    int fields[6] = {0,1,1,0,0,0};
    bool utc = false;
    for(int i = 0; i < argc; i++){
        if(i == 6 || args[i]->type == BOOL){
            Value_check_type(node,"timestamp",args[i],BOOL);
            utc = AS_BOOL(args[i]);
            continue;
        }
        Value_check_type(node,"timestamp",args[i],NUMBER);
        fields[i] = (int)AS_NUMBER(args[i]);
    }

    struct tm parts = {
        .tm_year = fields[0] - 1900, .tm_mon = fields[1] - 1, .tm_mday = fields[2],
        .tm_hour = fields[3], .tm_min = fields[4], .tm_sec = fields[5], .tm_isdst = -1,
    };
    time_t seconds = utc ? timegm(&parts) : mktime(&parts);
    return makeNumber((double)seconds * 1000.0);
}

static const module_function_t Time_List[] = {
    {"now",&time_now},
    {"monotonic",&time_monotonic},
    {"date",&time_date},
    {"format",&time_format},
    {"iso",&time_iso},
    {"timestamp",&time_timestamp},
    {NULL,NULL}
};

void time_define_all(visitor_t *visitor, scope_t *scope){
    (void)visitor;
    modules_define_functions(scope,Time_List);
}
