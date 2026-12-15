/**
 * @file math.c
 * @brief le module `math` : import math, puis math.sqrt(2), math.PI...
 *        Le même que src/math.c, pour la VM.
 */

#include <math.h>
#include <time.h>
#include <stdint.h>
#include <unistd.h>

#include "ceflo.h"


static double math_number(VM *vm, const char *name, Value value){
    native_check_type(vm,name,value,"number");
    return AS_NUMBER(value);
}

#define MATH_UNARY(NAME, EXPR)                                      \
    static Value math_##NAME(VM *vm, int argc, Value *args){        \
        native_check_args(vm,#NAME,argc,1);                         \
        double x = math_number(vm,#NAME,args[0]);                   \
        return NUMBER_VAL(EXPR);                                    \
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

static Value math_is_nan(VM *vm, int argc, Value *args){
    native_check_args(vm,"is_nan",argc,1);
    return BOOL_VAL(IS_NUMBER(args[0]) && isnan(AS_NUMBER(args[0])));
}

static Value math_is_finite(VM *vm, int argc, Value *args){
    native_check_args(vm,"is_finite",argc,1);
    return BOOL_VAL(IS_NUMBER(args[0]) && isfinite(AS_NUMBER(args[0])));
}

#define MATH_BINARY(NAME, EXPR)                                     \
    static Value math_##NAME(VM *vm, int argc, Value *args){        \
        native_check_args(vm,#NAME,argc,2);                         \
        double x = math_number(vm,#NAME,args[0]);                   \
        double y = math_number(vm,#NAME,args[1]);                   \
        return NUMBER_VAL(EXPR);                                    \
    }

MATH_BINARY(pow,pow(x,y))
MATH_BINARY(atan2,atan2(x,y))
MATH_BINARY(hypot,hypot(x,y))

// min(a, b, c...) ou min([a, b, c])
static Value math_extreme(VM *vm, const char *name, Value *args, int argc, bool want_max){
    if(argc == 1 && IS_LIST(args[0])){
        argc = AS_LIST(args[0])->count;
        args = AS_LIST(args[0])->items;
    }
    if(argc == 0)
        vm_error(vm,"`%s` attend au moins un nombre",name);
    double best = math_number(vm,name,args[0]);
    for(int i = 1; i < argc; i++){
        double x = math_number(vm,name,args[i]);
        if(want_max ? x > best : x < best)
            best = x;
    }
    return NUMBER_VAL(best);
}

static Value math_min(VM *vm, int argc, Value *args){
    return math_extreme(vm,"min",args,argc,false);
}

static Value math_max(VM *vm, int argc, Value *args){
    return math_extreme(vm,"max",args,argc,true);
}

// clamp(x, min, max)
static Value math_clamp(VM *vm, int argc, Value *args){
    native_check_args(vm,"clamp",argc,3);
    double x = math_number(vm,"clamp",args[0]);
    double low = math_number(vm,"clamp",args[1]);
    double high = math_number(vm,"clamp",args[2]);
    return NUMBER_VAL(x < low ? low : (x > high ? high : x));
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
static Value math_random(VM *vm, int argc, Value *args){
    (void)args;
    native_check_args(vm,"random",argc,0);
    return NUMBER_VAL(math_unit());
}

// random_int(a, b) : un entier entre a et b, les deux compris
static Value math_random_int(VM *vm, int argc, Value *args){
    native_check_args(vm,"random_int",argc,2);
    double low = ceil(math_number(vm,"random_int",args[0]));
    double high = floor(math_number(vm,"random_int",args[1]));
    if(high < low)
        vm_error(vm,"`random_int` : %g est plus grand que %g",low,high);
    return NUMBER_VAL(low + floor(math_unit() * (high - low + 1)));
}

// choice(liste) : un élément au hasard, ou none si la liste est vide
static Value math_choice(VM *vm, int argc, Value *args){
    native_check_args(vm,"choice",argc,1);
    native_check_type(vm,"choice",args[0],"list");
    ObjList *list = AS_LIST(args[0]);
    if(list->count == 0)
        return NONE_VAL;
    Value item = list->items[(int)floor(math_unit() * list->count)];
    value_share(item);
    return item;
}

// shuffle(liste) : mélange la liste sur place et la retourne
static Value math_shuffle(VM *vm, int argc, Value *args){
    native_check_args(vm,"shuffle",argc,1);
    native_check_type(vm,"shuffle",args[0],"list");
    ObjList *list = AS_LIST(args[0]);
    for(int i = list->count - 1; i > 0; i--){
        int j = (int)floor(math_unit() * (i + 1));
        Value saved = list->items[i];
        list->items[i] = list->items[j];
        list->items[j] = saved;
    }
    return args[0];
}

static Value math_seed(VM *vm, int argc, Value *args){
    native_check_args(vm,"seed",argc,1);
    double seed = math_number(vm,"seed",args[0]);
    random_state = (uint64_t)fabs(seed) * 0x9E3779B97F4A7C15ULL + 1;
    return NONE_VAL;
}

const native_function Math_List[] = {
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

void math_define_constants(VM *vm, ObjModule *module){
    natives_module_set(vm,module,"PI",NUMBER_VAL(acos(-1.0)),true);
    natives_module_set(vm,module,"E",NUMBER_VAL(exp(1.0)),true);
    natives_module_set(vm,module,"INF",NUMBER_VAL(INFINITY),true);
    natives_module_set(vm,module,"NAN",NUMBER_VAL(NAN),true);
}
