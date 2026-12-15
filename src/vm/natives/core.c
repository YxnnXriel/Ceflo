#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "ceflo.h"
#include "str.h"

static void core_release_buffer(VM *vm, void *pointer){
    (void)vm;
    Buffer_Free(pointer);
}

// Écrit le texte d'une valeur, comme println. Une chaîne s'écrit sans copie.
static void core_write(VM *vm, FILE *file, Value value){
    if(IS_STRING(value)){
        fwrite(AS_CSTRING(value),1,(size_t)AS_STRING(value)->length,file);
        return;
    }

    buffer_t buffer;
    newBuffer(&buffer);
    vm_hold(vm,core_release_buffer,&buffer);     // un __str__ peut lancer une erreur
    vm_value_to_buffer(vm,&buffer,value);
    vm_drop(vm);
    fwrite(buffer.data,1,buffer.size,file);
    Buffer_Free(&buffer);
}

static Value core_print(VM *vm, int argc, Value *args){
    for(int i = 0; i < argc; i++)
        core_write(vm,stdout,args[i]);
    return NONE_VAL;
}

static Value core_println(VM *vm, int argc, Value *args){
    core_print(vm,argc,args);
    fputc('\n',stdout);
    return NONE_VAL;
}

// Lit une ligne sans sa fin de ligne. Retourne false à la fin de l'entrée.
static bool core_read_line(buffer_t *line){
    int carac = fgetc(stdin);
    if(carac == EOF)
        return false;

    while(carac != EOF && carac != '\n'){
        Buffer_Append_Char(line,(char)carac);
        carac = fgetc(stdin);
    }

    if(line->size > 0 && line->data[line->size - 1] == '\r'){
        line->size -= 1;
        line->data[line->size] = '\0';
    }
    return true;
}

// input("prompt") : la ligne lue, ou none à la fin de l'entrée
static Value core_input(VM *vm, int argc, Value *args){
    core_print(vm,argc,args);
    fflush(stdout);

    buffer_t line;
    newBuffer(&line);

    Value result = core_read_line(&line) ?
        OBJ_VAL(string_new(vm,line.data,(int)line.size)) : NONE_VAL;

    Buffer_Free(&line);
    return result;
}

static Value core_nextInt(VM *vm, int argc, Value *args){
    core_print(vm,argc,args);
    fflush(stdout);

    buffer_t line;
    newBuffer(&line);

    char *end = NULL;
    double number = 0;
    bool valid = core_read_line(&line);
    if(valid){
        number = strtod(line.data,&end);
        valid = end != line.data && *end == '\0';
    }
    Buffer_Free(&line);

    if(!valid)
        vm_error(vm,"`nextInt` : un nombre était attendu");

    return NUMBER_VAL(number);
}

static Value core_exit(VM *vm, int argc, Value *args){
    if(argc == 0)
        exit(0);

    native_check_args(vm,"exit",argc,1);
    native_check_type(vm,"exit",args[0],"number");

    // Comme un char : exit(256) vaut 0 et exit(-1) vaut 255.
    double number = AS_NUMBER(args[0]);
    char code = isfinite(number) ? (char)(int)fmod(number,256) : '\0';
    exit((int)code & 0xFF);
}


//                          ===================================== $FORMAT =================================================


/*
    format("${a}") avec un texte écrit dans le code est compilé (compiler.h) :
    ${a} y voit les variables locales. Cette native ne reçoit donc qu'un texte
    calculé pendant l'exécution, où plus aucun nom n'est connu.
*/
static ObjString *core_format_text(VM *vm, const char *name, int argc, Value *args){
    native_check_args(vm,name,argc,1);
    native_check_type(vm,name,args[0],"str");

    ObjString *format = AS_STRING(args[0]);
    if(memchr(format->chars,'$',(size_t)format->length) == NULL)
        return format;

    buffer_t out;
    newBuffer(&out);

    for(int i = 0; i < format->length; i++){
        char carac = format->chars[i];

        if(carac == '\\' && i + 1 < format->length && format->chars[i + 1] == '$'){
            Buffer_Append_Char(&out,'$');
            i += 1;
        }else if(carac == '$' && i + 1 < format->length && format->chars[i + 1] == '{'){
            Buffer_Free(&out);
            vm_error(vm,"`%s` : le texte doit être écrit dans le code pour utiliser ${...}",name);
        }else{
            Buffer_Append_Char(&out,carac);
        }
    }

    ObjString *result = string_new(vm,out.data,(int)out.size);
    Buffer_Free(&out);
    return result;
}

static Value core_format(VM *vm, int argc, Value *args){
    return OBJ_VAL(core_format_text(vm,"format",argc,args));
}

static Value core_printf(VM *vm, int argc, Value *args){
    core_write(vm,stdout,OBJ_VAL(core_format_text(vm,"printf",argc,args)));
    return NONE_VAL;
}


//                          ===================================== $TABLE ==================================================


// range(5) donne [0, 1, 2, 3, 4], range(2, 5) [2, 3, 4], range(10, 0, -3) [10, 7, 4, 1]
static Value core_range(VM *vm, int argc, Value *args){
    if(argc < 1 || argc > 3)
        vm_error(vm,"`range` prend de 1 à 3 arguments, mais en reçoit %d",argc);
    for(int i = 0; i < argc; i++)
        native_check_type(vm,"range",args[i],"number");

    double start = argc == 1 ? 0 : AS_NUMBER(args[0]);
    double end = argc == 1 ? AS_NUMBER(args[0]) : AS_NUMBER(args[1]);
    double step = argc == 3 ? AS_NUMBER(args[2]) : 1;
    if(step == 0 || !isfinite(step))
        vm_error(vm,"`range` : le pas ne peut pas être 0");
    if((end - start) / step > 100000000)
        vm_error(vm,"`range` : liste trop longue");

    // Le GC ne tourne jamais pendant une allocation : la liste n'a pas besoin d'être protégée.
    ObjList *result = list_new(vm);
    for(double x = start; step > 0 ? x < end : x > end; x += step)
        list_append(vm,result,NUMBER_VAL(x));
    return OBJ_VAL(result);
}

// type(3) donne "int", type("a") "str", type(new Point()) "Point"
static Value core_type(VM *vm, int argc, Value *args){
    native_check_args(vm,"type",argc,1);
    const char *name = value_typer_name(args[0]);
    return OBJ_VAL(string_new(vm,name,(int)strlen(name)));
}

// assert(condition, "message") : lance une erreur si la condition est fausse
static Value core_assert(VM *vm, int argc, Value *args){
    if(argc != 1 && argc != 2)
        vm_error(vm,"`assert` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    if(value_is_true(args[0]))
        return NONE_VAL;
    if(argc == 2 && IS_STRING(args[1]))
        vm_error(vm,"%s",AS_STRING(args[1])->chars);
    vm_error(vm,"`assert` : la condition est fausse");
}


typedef struct{
    const char *name;
    NativeFn function;
}core_function;

static const core_function Core_List[] = {
    {"println",&core_println},
    {"print",&core_print},
    {"input",&core_input},
    {"format",&core_format},
    {"printf",&core_printf},
    {"nextInt",&core_nextInt},
    {"exit",&core_exit},
    {"range",&core_range},
    {"type",&core_type},
    {"assert",&core_assert},
    {NULL,NULL}
};

void natives_define_core(VM *vm, int argc, char **argv){
    for(const core_function *item = Core_List; item->name != NULL; item++)
        vm_define_builtin(vm,item->name,item->function);

    // Le GC ne tourne jamais pendant une allocation : la liste n'a pas besoin d'être protégée.
    ObjList *arguments = list_new(vm);
    for(int i = 0; i < argc; i++)
        list_append(vm,arguments,OBJ_VAL(string_new(vm,argv[i],(int)strlen(argv[i]))));
    vm_define_builtin_value(vm,"argv",OBJ_VAL(arguments));
}
