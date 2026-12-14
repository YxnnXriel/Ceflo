/**
 * @file math.c
 * @brief le module `math` : import math, puis math.sqrt(2), math.PI...
 */

#include <math.h>
#include <time.h>
#include <unistd.h>

#include "include/modules.h"
#include "include/error.h"

static double math_number(ast_t *node, const char *name, value_t *value){
    Value_check_type(node,name,value,NUMBER);
    return AS_NUMBER(value);
}

#define MATH_UNARY(NAME, EXPR)                                                              \
    static value_t *math_##NAME(visitor_t *visitor, ast_t *node, value_t **args, int argc){ \
        (void)visitor;                                                                      \
        Value_check_args(node,#NAME,argc,1);                                                \
        double x = math_number(node,#NAME,args[0]);                                         \
        return makeNumber(EXPR);                                                            \
    }

MATH_UNARY(sqrt,sqrt(x))
MATH_UNARY(cbrt,cbrt(x))
MATH_UNARY(abs,fabs(x))
MATH_UNARY(floor,floor(x))
MATH_UNARY(ceil,ceil(x))
MATH_UNARY(round,round(x))
MATH_UNARY(trunc,trunc(x))
MATH_UNARY(sin,sin(x))
MATH_UNARY(cos,cos(x))
MATH_UNARY(tan,tan(x))
MATH_UNARY(asin,asin(x))
MATH_UNARY(acos,acos(x))
MATH_UNARY(atan,atan(x))
MATH_UNARY(exp,exp(x))
MATH_UNARY(log,log(x))
MATH_UNARY(log2,log2(x))
MATH_UNARY(log10,log10(x))
MATH_UNARY(sign,(double)((x > 0) - (x < 0)))

static value_t *math_is_nan(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"is_nan",argc,1);
    return makeBool(args[0]->type == NUMBER && isnan(AS_NUMBER(args[0])));
}

static value_t *math_is_finite(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"is_finite",argc,1);
    return makeBool(args[0]->type == NUMBER && isfinite(AS_NUMBER(args[0])));
}

#define MATH_BINARY(NAME, EXPR)                                                             \
    static value_t *math_##NAME(visitor_t *visitor, ast_t *node, value_t **args, int argc){ \
        (void)visitor;                                                                      \
        Value_check_args(node,#NAME,argc,2);                                                \
        double x = math_number(node,#NAME,args[0]);                                         \
        double y = math_number(node,#NAME,args[1]);                                         \
        return makeNumber(EXPR);                                                            \
    }

MATH_BINARY(pow,pow(x,y))
MATH_BINARY(atan2,atan2(x,y))
MATH_BINARY(hypot,hypot(x,y))

// min(a, b, c...) ou min([a, b, c])
static value_t *math_extreme(ast_t *node, const char *name, value_t **args, int argc, bool want_max){
    if(argc == 0)
        visitor_error(node,"`%s` attend au moins un nombre",name);
    double best = math_number(node,name,args[0]);
    for(int i = 1; i < argc; i++){
        double x = math_number(node,name,args[i]);
        if(want_max ? x > best : x < best)
            best = x;
    }
    return makeNumber(best);
}

static value_t *math_min(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc == 1 && args[0]->type == LIST)
        return math_extreme(node,"min",(value_t**)AS_LIST(args[0])->Item,AS_LIST(args[0])->Size,false);
    return math_extreme(node,"min",args,argc,false);
}

static value_t *math_max(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc == 1 && args[0]->type == LIST)
        return math_extreme(node,"max",(value_t**)AS_LIST(args[0])->Item,AS_LIST(args[0])->Size,true);
    return math_extreme(node,"max",args,argc,true);
}

// clamp(x, min, max)
static value_t *math_clamp(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"clamp",argc,3);
    double x = math_number(node,"clamp",args[0]);
    double low = math_number(node,"clamp",args[1]);
    double high = math_number(node,"clamp",args[2]);
    return makeNumber(x < low ? low : (x > high ? high : x));
}


//                          ===================================== $HASARD ==============================================


// xorshift64* : rapide, et le même `seed` redonne la même suite.
static uint64_t random_state;

static uint64_t math_next(void){
    if(random_state == 0)
        random_state = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32) ^ 0x9E3779B97F4A7C15ULL;
    random_state ^= random_state >> 12;
    random_state ^= random_state << 25;
    random_state ^= random_state >> 27;
    return random_state * 0x2545F4914F6CDD1DULL;
}

static double math_unit(void){
    return (double)(math_next() >> 11) / 9007199254740992.0;
}

// random() : un nombre dans [0, 1[
static value_t *math_random(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;(void)args;
    Value_check_args(node,"random",argc,0);
    return makeNumber(math_unit());
}

// random_int(a, b) : un entier entre a et b, les deux compris
static value_t *math_random_int(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"random_int",argc,2);
    double low = ceil(math_number(node,"random_int",args[0]));
    double high = floor(math_number(node,"random_int",args[1]));
    if(high < low)
        visitor_error(node,"`random_int` : %g est plus grand que %g",low,high);
    return makeNumber(low + floor(math_unit() * (high - low + 1)));
}

// choice(liste) : un élément au hasard, ou none si la liste est vide
static value_t *math_choice(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"choice",argc,1);
    Value_check_type(node,"choice",args[0],LIST);
    list_t *list = AS_LIST(args[0]);
    if(list->Size == 0)
        return makeNone();
    return list->Item[(int)floor(math_unit() * list->Size)];
}

// shuffle(liste) : mélange la liste sur place et la retourne
static value_t *math_shuffle(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"shuffle",argc,1);
    Value_check_type(node,"shuffle",args[0],LIST);
    list_t *list = AS_LIST(args[0]);
    for(int i = list->Size - 1; i > 0; i--){
        int j = (int)floor(math_unit() * (i + 1));
        void *saved = list->Item[i];
        list->Item[i] = list->Item[j];
        list->Item[j] = saved;
    }
    return args[0];
}

static value_t *math_seed(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"seed",argc,1);
    double seed = math_number(node,"seed",args[0]);
    random_state = (uint64_t)fabs(seed) * 0x9E3779B97F4A7C15ULL + 1;
    return makeNone();
}

static const module_function_t Math_List[] = {
    {"sqrt",&math_sqrt}, {"cbrt",&math_cbrt}, {"abs",&math_abs},
    {"floor",&math_floor}, {"ceil",&math_ceil}, {"round",&math_round}, {"trunc",&math_trunc},
    {"sin",&math_sin}, {"cos",&math_cos}, {"tan",&math_tan},
    {"asin",&math_asin}, {"acos",&math_acos}, {"atan",&math_atan}, {"atan2",&math_atan2},
    {"exp",&math_exp}, {"log",&math_log}, {"log2",&math_log2}, {"log10",&math_log10},
    {"pow",&math_pow}, {"hypot",&math_hypot}, {"sign",&math_sign},
    {"min",&math_min}, {"max",&math_max}, {"clamp",&math_clamp},
    {"is_nan",&math_is_nan}, {"is_finite",&math_is_finite},
    {"random",&math_random}, {"random_int",&math_random_int},
    {"choice",&math_choice}, {"shuffle",&math_shuffle}, {"seed",&math_seed},
    {NULL,NULL}
};

void math_define_all(visitor_t *visitor, scope_t *scope){
    (void)visitor;
    modules_define_functions(scope,Math_List);
    scope_define(scope,"PI",makeNumber(acos(-1.0)))->is_const = true;
    scope_define(scope,"E",makeNumber(exp(1.0)))->is_const = true;
    scope_define(scope,"INF",makeNumber(INFINITY))->is_const = true;
    scope_define(scope,"NAN",makeNumber(NAN))->is_const = true;
}
