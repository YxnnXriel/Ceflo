/**
 * @file parser.c
 * @author Yann Ariel (yannariel13@gmail.com)
 * @brief analyse descendante : une fonction par règle de GRAMMAIRE.md
 * @copyright Copyright (c) 2023
 */

#include <stdlib.h>
#include <string.h>

#include "include/parser.h"
#include "include/error.h"
#include "include/str.h"

#define TYPE(parser) ((parser)->current.type)
#define VALUE(parser) ((parser)->current.value)

static ast_t *parser_parse_statment(parser_t *parser);
static ast_t *parser_parse_statments(parser_t *parser);
static ast_t *parser_parse_block(parser_t *parser);
static ast_t *parser_parse_expr(parser_t *parser);
static ast_t *parser_parse_factor(parser_t *parser);
static ast_t *parser_parse_function_definition(parser_t *parser);
static ast_t *parser_parse_async(parser_t *parser);


//                          ===================================== $OUTILS ==============================================


static _Noreturn void parser_error_expected(parser_t *parser, const char *expected){
    error_syntax(
        parser->lexer->fileName,
        parser->current.line,
        parser->current.colone,
        "`%s` attendu, mais `%s` trouvé",
        expected,
        token_to_string(TYPE(parser))
    );
}

static _Noreturn void parser_error_here(parser_t *parser, const char *message){
    error_syntax(parser->lexer->fileName,parser->current.line,parser->current.colone,"%s",message);
}

static void newParser(parser_t *parser, lexer_t *lexer){
    memset(parser,0,sizeof(*parser));
    parser->lexer = lexer;
    parser->prev.type = TOKEN_EOF;
    parser->current = lexer_get_next_token(lexer);
}

static void freeParser(parser_t *parser){
    freeToken(&parser->prev);
    freeToken(&parser->current);
}

/**
 * @brief passe au jeton suivant : l'ancien jeton reste lisible dans parser->prev
 */
static void parser_advance(parser_t *parser){
    freeToken(&parser->prev);
    parser->prev = parser->current;
    parser->current = lexer_get_next_token(parser->lexer);
}

static void parser_eat(parser_t *parser, TokenEnum type){
    if(TYPE(parser) != type)
        parser_error_expected(parser,token_to_string(type));
    parser_advance(parser);
}

static bool parser_match(parser_t *parser, TokenEnum type){
    if(TYPE(parser) != type)
        return false;
    parser_advance(parser);
    return true;
}

static ast_t *parser_new_node(parser_t *parser, ast_type type){
    return newAstWithLine(type,parser->lexer->fileName,parser->current.line,parser->current.colone);
}

static void parser_check_depth(parser_t *parser){
    if(ceflo_stack_exceeded())
        parser_error_here(parser,"code trop profondément imbriqué");
}

/**
 * @brief lit un nom et en donne une copie
 */
static char *parser_eat_id(parser_t *parser){
    char *name = NULL;
    if(TYPE(parser) != TOKEN_ID)
        parser_error_expected(parser,"identifiant");
    allowChar(&name,VALUE(parser));
    parser_advance(parser);
    return name;
}


// Après un `.`, un mot réservé est un nom comme un autre : `promesse.catch(f)`.
static char *parser_eat_member(parser_t *parser){
    if(!token_is_keyword(TYPE(parser)))
        return parser_eat_id(parser);
    char *name = NULL;
    allowChar(&name,token_to_string(TYPE(parser)));
    parser_advance(parser);
    return name;
}


//                          ===================================== $EXPRESSIONS ==========================================


static list_t *parser_parse_call_args(parser_t *parser){
    list_t *args = newList();

    parser_eat(parser,TOKEN_LPARENT);
    if(TYPE(parser) != TOKEN_RPARENT){
        do{
            List_Append(args,parser_parse_expr(parser));
        }while(parser_match(parser,TOKEN_COMA));
    }
    parser_eat(parser,TOKEN_RPARENT);

    return args;
}

static ast_t *parser_parse_number(parser_t *parser){
    ast_t *number = parser_new_node(parser,AST_NUMBER);
    number->number_value = strtod(VALUE(parser),NULL);
    parser_advance(parser);
    return number;
}

static ast_t *parser_parse_string(parser_t *parser){
    ast_t *string = parser_new_node(parser,AST_STRING);
    string->string_lenght = parser->current.lenght;
    string->string_value = ceflo_alloc((size_t)string->string_lenght + 1);
    memcpy(string->string_value,VALUE(parser),(size_t)string->string_lenght);
    parser_advance(parser);
    return string;
}

static ast_t *parser_parse_char(parser_t *parser){
    ast_t *carac = parser_new_node(parser,AST_CHAR);
    carac->char_value = VALUE(parser)[0];
    parser_advance(parser);
    return carac;
}

static ast_t *parser_parse_bool(parser_t *parser){
    ast_t *boolean = parser_new_node(parser,AST_BOOL);
    boolean->bool_value = TYPE(parser) == TOKEN_TRUE;
    parser_advance(parser);
    return boolean;
}

static ast_t *parser_parse_list(parser_t *parser){
    ast_t *list = parser_new_node(parser,AST_LIST);
    list->list_compound = newList();

    parser_eat(parser,TOKEN_LBRACE);
    if(TYPE(parser) != TOKEN_RBRACE){
        do{
            List_Append(list->list_compound,parser_parse_expr(parser));
        }while(parser_match(parser,TOKEN_COMA));
    }
    parser_eat(parser,TOKEN_RBRACE);

    return list;
}

// new Nom(args)  ou  new Nom
static ast_t *parser_parse_new(parser_t *parser){
    ast_t *node = parser_new_node(parser,AST_STRUCT);
    parser_eat(parser,TOKEN_NEW);
    node->function_call_name = parser_eat_id(parser);
    node->function_call_args = TYPE(parser) == TOKEN_LPARENT && !parser->current.newline_before ?
        parser_parse_call_args(parser) : newList();
    return node;
}

// @type(args)
static ast_t *parser_parse_type_call(parser_t *parser){
    ast_t *node = parser_new_node(parser,AST_TYPE_CALL);
    parser_eat(parser,TOKEN_AT_SIGN);
    node->function_call_name = parser_eat_id(parser);
    node->function_call_args = parser_parse_call_args(parser);
    return node;
}

static ast_t *parser_string_from_id(parser_t *parser){
    ast_t *string = parser_new_node(parser,AST_STRING);
    string->string_lenght = (int)strlen(VALUE(parser));
    allowChar(&string->string_value,VALUE(parser));
    return string;
}

/**
 * @brief une entrée de map, comme en TypeScript :
 *        { nom: 1, "avec espace": 2, 3: 4, [calcul]: 5, raccourci }
 */
static void parser_parse_map_entry(parser_t *parser, list_t *items){
    ast_t *key = NULL;

    if(TYPE(parser) == TOKEN_ID){
        key = parser_string_from_id(parser);
        parser_advance(parser);

        // { raccourci } veut dire { raccourci: raccourci }
        if(TYPE(parser) == TOKEN_COMA || TYPE(parser) == TOKEN_RBRACKET){
            ast_t *variable = newAstWithLine(AST_VARIABLE,key->file,key->line,key->colone);
            allowChar(&variable->variable_name,key->string_value);
            List_Append(items,key);
            List_Append(items,variable);
            return;
        }
    }else if(TYPE(parser) == TOKEN_STRING){
        key = parser_parse_string(parser);
    }else if(TYPE(parser) == TOKEN_INTEGER || TYPE(parser) == TOKEN_FLOAT){
        key = parser_parse_number(parser);
    }else if(TYPE(parser) == TOKEN_LBRACE){
        parser_advance(parser);
        key = parser_parse_expr(parser);
        parser_eat(parser,TOKEN_RBRACE);
    }else{
        parser_error_expected(parser,"clé");
    }

    parser_eat(parser,TOKEN_COLON);
    List_Append(items,key);
    List_Append(items,parser_parse_expr(parser));
}

static ast_t *parser_parse_map(parser_t *parser){
    ast_t *map = parser_new_node(parser,AST_MAP);
    map->list_compound = newList();

    parser_eat(parser,TOKEN_LBRACKET);
    while(TYPE(parser) != TOKEN_RBRACKET){
        parser_parse_map_entry(parser,map->list_compound);
        if(!parser_match(parser,TOKEN_COMA))
            break;
    }
    parser_eat(parser,TOKEN_RBRACKET);

    return map;
}

static ast_t *parser_parse_primary(parser_t *parser){
    ast_t *node = NULL;

    switch(TYPE(parser)){
        case TOKEN_INTEGER:
        case TOKEN_FLOAT:
            return parser_parse_number(parser);
        case TOKEN_STRING:
            return parser_parse_string(parser);
        case TOKEN_CHAR:
            return parser_parse_char(parser);
        case TOKEN_TRUE:
        case TOKEN_FALSE:
            return parser_parse_bool(parser);
        case TOKEN_NONE:
            node = parser_new_node(parser,AST_NONE);
            parser_advance(parser);
            return node;
        case TOKEN_ID:
            node = parser_new_node(parser,AST_VARIABLE);
            node->variable_name = parser_eat_id(parser);
            return node;
        case TOKEN_LBRACE:
            return parser_parse_list(parser);
        case TOKEN_LBRACKET:
            return parser_parse_map(parser);
        case TOKEN_NEW:
            return parser_parse_new(parser);
        case TOKEN_AT_SIGN:
            return parser_parse_type_call(parser);
        case TOKEN_LFUNC:
            return parser_parse_function_definition(parser);
        case TOKEN_ASYNC:
            return parser_parse_async(parser);
        case TOKEN_LPARENT:
            parser_advance(parser);
            node = parser_parse_expr(parser);
            parser_eat(parser,TOKEN_RPARENT);
            return node;
        default:
            parser_error_expected(parser,"expression");
    }
}

/**
 * @brief les suites `.nom`, `[index]` et `(args)`
 *
 * Comme les `;` sont facultatifs, `[` et `(` doivent rester sur la même ligne :
 * sinon `println(a)` suivi de `[1,2].print()` serait lu comme un accès à la liste.
 */
static ast_t *parser_parse_postfix(parser_t *parser){
    ast_t *value = parser_parse_primary(parser);

    while(true){
        if(TYPE(parser) == TOKEN_DOT){
            ast_t *access = parser_new_node(parser,AST_OBJ_ACCESS);
            parser_advance(parser);
            access->left = value;
            access->colone = parser->current.colone;
            access->line = parser->current.line;
            access->variable_name = parser_eat_member(parser);
            value = access;
        }else if(TYPE(parser) == TOKEN_LBRACE && !parser->current.newline_before){
            ast_t *access = parser_new_node(parser,AST_LIST_ACCESS);
            parser_advance(parser);
            access->left = value;
            access->list_ptr = parser_parse_expr(parser);
            parser_eat(parser,TOKEN_RBRACE);
            value = access;
        }else if(TYPE(parser) == TOKEN_LPARENT && !parser->current.newline_before){
            ast_t *call = parser_new_node(parser,AST_FUNCTION_CALL);
            call->left = value;
            call->function_call_args = parser_parse_call_args(parser);
            value = call;
        }else{
            return value;
        }
    }
}

static ast_t *parser_parse_factor(parser_t *parser){
    parser_check_depth(parser);

    // await f() + 1 se lit (await f()) + 1
    if(TYPE(parser) == TOKEN_AWAIT){
        ast_t *await = parser_new_node(parser,AST_AWAIT);
        parser_advance(parser);
        await->right = parser_parse_factor(parser);
        return await;
    }

    if(TYPE(parser) == TOKEN_MINUS || TYPE(parser) == TOKEN_NOT){
        ast_t *unop = parser_new_node(parser,AST_UNOP);
        unop->op = TYPE(parser);
        parser_advance(parser);
        unop->right = parser_parse_factor(parser);
        return unop;
    }

    return parser_parse_postfix(parser);
}

static ast_t *parser_new_binop(parser_t *parser, ast_t *left){
    ast_t *binop = parser_new_node(parser,AST_BINOP);
    binop->left = left;
    binop->op = TYPE(parser);
    parser_advance(parser);
    return binop;
}

static ast_t *parser_parse_term(parser_t *parser){
    ast_t *value = parser_parse_factor(parser);

    while(TYPE(parser) == TOKEN_MULT || TYPE(parser) == TOKEN_DIV || TYPE(parser) == TOKEN_MODULO){
        ast_t *binop = parser_new_binop(parser,value);
        binop->right = parser_parse_factor(parser);
        value = binop;
    }

    return value;
}

static ast_t *parser_parse_expression(parser_t *parser){
    ast_t *value = parser_parse_term(parser);

    while(TYPE(parser) == TOKEN_PLUS || TYPE(parser) == TOKEN_MINUS){
        ast_t *binop = parser_new_binop(parser,value);
        binop->right = parser_parse_term(parser);
        value = binop;
    }

    return value;
}

static ast_t *parser_parse_comparison(parser_t *parser){
    ast_t *value = parser_parse_expression(parser);

    while(TYPE(parser) == TOKEN_SUP || TYPE(parser) == TOKEN_SUP_EQUAL ||
          TYPE(parser) == TOKEN_INF || TYPE(parser) == TOKEN_INF_EQUAL){
        ast_t *binop = parser_new_binop(parser,value);
        binop->right = parser_parse_expression(parser);
        value = binop;
    }

    return value;
}

static ast_t *parser_parse_equality(parser_t *parser){
    ast_t *value = parser_parse_comparison(parser);

    while(TYPE(parser) == TOKEN_EQUAL_EQUAL || TYPE(parser) == TOKEN_DIF){
        ast_t *binop = parser_new_binop(parser,value);
        binop->right = parser_parse_comparison(parser);
        value = binop;
    }

    return value;
}

static ast_t *parser_parse_and(parser_t *parser){
    ast_t *value = parser_parse_equality(parser);

    while(TYPE(parser) == TOKEN_AND){
        ast_t *binop = parser_new_binop(parser,value);
        binop->right = parser_parse_equality(parser);
        value = binop;
    }

    return value;
}

static ast_t *parser_parse_or(parser_t *parser){
    ast_t *value = parser_parse_and(parser);

    while(TYPE(parser) == TOKEN_OR){
        ast_t *binop = parser_new_binop(parser,value);
        binop->right = parser_parse_and(parser);
        value = binop;
    }

    return value;
}

// condition ? alors : sinon     (sans `: sinon`, la valeur vaut none)
static ast_t *parser_parse_expr(parser_t *parser){
    ast_t *value = parser_parse_or(parser);

    if(TYPE(parser) != TOKEN_MARK)
        return value;

    ast_t *ternary = parser_new_node(parser,AST_TERNARY);
    parser_advance(parser);
    ternary->if_expr = value;
    ternary->if_other = parser_parse_expr(parser);
    ternary->else_body = parser_match(parser,TOKEN_COLON) ?
        parser_parse_expr(parser) : parser_new_node(parser,AST_NONE);

    return ternary;
}


//                          ===================================== $DEFINITIONS ==========================================


// x::type
static char *parser_parse_static_type(parser_t *parser){
    if(TYPE(parser) == TOKEN_NONE)
        parser_error_here(parser,"`none` ne peut pas être le type d'une variable");
    return parser_eat_id(parser);
}

// var a = 1, b::int = 2    /    const K = 3
static ast_t *parser_parse_variable_definition(parser_t *parser){
    bool is_const = TYPE(parser) == TOKEN_CONST;
    parser_advance(parser);

    ast_t *first = NULL;
    ast_t *last = NULL;

    do{
        ast_t *var = parser_new_node(parser,AST_VARIABLE_DEFINITION);
        var->is_const = is_const;
        var->variable_definition_name = parser_eat_id(parser);

        if(parser_match(parser,TOKEN_DOUBLE_COLON))
            var->variable_definition_static_type_name = parser_parse_static_type(parser);

        if(parser_match(parser,TOKEN_EQUAL)){
            var->variable_definition_value = parser_parse_expr(parser);
        }else if(is_const){
            parser_error_here(parser,"une constante doit recevoir une valeur");
        }

        if(first == NULL)
            first = var;
        else
            last->left = var;
        last = var;
    }while(parser_match(parser,TOKEN_COMA));

    return first;
}

// a, b::int     `self` n'est pas un vrai paramètre : l'appelant ne le passe pas
static void parser_parse_function_args(parser_t *parser, ast_t *function, TokenEnum end){
    function->function_definition_args = newList();

    if(TYPE(parser) == end)
        return;

    do{
        ast_t *arg = parser_new_node(parser,AST_VARIABLE);
        arg->variable_name = parser_eat_id(parser);

        if(parser_match(parser,TOKEN_DOUBLE_COLON))
            arg->variable_definition_static_type_name = parser_parse_static_type(parser);

        if(strcmp(arg->variable_name,"self") == 0){
            if(function->is_define_self)
                error_syntax(arg->file,arg->line,arg->colone,"`self` est déclaré plusieurs fois");
            function->is_define_self = true;
        }else{
            List_Append(function->function_definition_args,arg);
        }
    }while(parser_match(parser,TOKEN_COMA));
}

/**
 * @brief les quatre écritures de CeFlo
 *
 *      func a(x, y) : int { }      avec parenthèses
 *      func a -> x, y : int { }    avec une flèche
 *      func a { }                  sans paramètre
 *      lfunc(x) { }                sans nom : c'est une valeur
 */
static ast_t *parser_parse_function_definition(parser_t *parser){
    bool is_lfunc = TYPE(parser) == TOKEN_LFUNC;
    ast_t *function = parser_new_node(parser,is_lfunc ? AST_LFUNC : AST_FUNCTION_DEFINITION);
    parser_advance(parser);

    if(is_lfunc){
        allowChar(&function->function_definition_name,"lfunc");
    }else{
        function->function_definition_name = parser_eat_id(parser);
    }

    if(parser_match(parser,TOKEN_ARROW)){
        parser_parse_function_args(parser,function,TOKEN_LBRACKET);
    }else if(parser_match(parser,TOKEN_LPARENT)){
        parser_parse_function_args(parser,function,TOKEN_RPARENT);
        parser_eat(parser,TOKEN_RPARENT);
    }else{
        function->function_definition_args = newList();
    }

    if(parser_match(parser,TOKEN_COLON)){
        // `: none` veut dire que le retour n'est pas vérifié
        if(!parser_match(parser,TOKEN_NONE))
            function->function_definition_return_type_name = parser_eat_id(parser);
    }

    int loop_depth = parser->loop_depth;
    parser->loop_depth = 0;
    parser->function_depth += 1;

    function->function_definition_body = parser_parse_block(parser);

    parser->function_depth -= 1;
    parser->loop_depth = loop_depth;

    return function;
}

// async func nom() { }  ou  async lfunc() { } : l'appel retourne une promesse
static ast_t *parser_parse_async(parser_t *parser){
    parser_eat(parser,TOKEN_ASYNC);
    if(TYPE(parser) != TOKEN_FUNC && TYPE(parser) != TOKEN_LFUNC)
        parser_error_expected(parser,"func");
    ast_t *function = parser_parse_function_definition(parser);
    function->is_async = true;
    return function;
}

static void parser_check_struct_method(parser_t *parser, ast_t *structure, ast_t *method){
    for(int i = 0; i < structure->struct_definition_item->Size; i++){
        ast_t *item = List_Get(structure->struct_definition_item,i);
        if(item->type != AST_FUNCTION_DEFINITION ||
           strcmp(item->function_definition_name,method->function_definition_name) != 0){
            continue;
        }

        // Seul __init__ se surcharge, et seulement par le nombre de paramètres.
        bool is_overload = strcmp(method->function_definition_name,"__init__") == 0 &&
            item->function_definition_args->Size != method->function_definition_args->Size;

        if(!is_overload){
            error_syntax(
                parser->lexer->fileName,
                method->line,
                method->colone,
                "la méthode `%s` est déjà définie à la ligne %d",
                method->function_definition_name,
                item->line
            );
        }
    }
}

static ast_t *parser_parse_struct_definition(parser_t *parser){
    ast_t *structure = parser_new_node(parser,AST_STRUCT_DEFINITION);
    parser_advance(parser);
    structure->struct_definition_name = parser_eat_id(parser);
    structure->struct_definition_item = newList();

    parser_eat(parser,TOKEN_LBRACKET);
    while(!parser_match(parser,TOKEN_RBRACKET)){
        if(parser_match(parser,TOKEN_SEMI))
            continue;

        ast_t *item = NULL;
        if(TYPE(parser) == TOKEN_VAR || TYPE(parser) == TOKEN_CONST){
            item = parser_parse_variable_definition(parser);
        }else if(TYPE(parser) == TOKEN_FUNC || TYPE(parser) == TOKEN_ASYNC){
            item = TYPE(parser) == TOKEN_ASYNC ? parser_parse_async(parser) : parser_parse_function_definition(parser);
            if(item->type != AST_FUNCTION_DEFINITION)
                parser_error_here(parser,"une méthode a un nom : `async func nom() { }`");
            parser_check_struct_method(parser,structure,item);
        }else{
            parser_error_here(parser,"une structure contient seulement des `var`, des `const` et des `func`");
        }
        List_Append(structure->struct_definition_item,item);
    }

    return structure;
}

// A = 1, A = -1 ou A = "x". Sans `=`, c'est la valeur précédente + 1, et 0 pour la première.
static ast_t *parser_parse_enum_value(parser_t *parser, ast_t *previous){
    if(!parser_match(parser,TOKEN_EQUAL)){
        if(previous != NULL && previous->type != AST_NUMBER)
            parser_error_here(parser,"une valeur qui suit un texte s'écrit avec son `=`");

        ast_t *number = parser_new_node(parser,AST_NUMBER);
        number->number_value = previous != NULL ? previous->number_value + 1 : 0;
        return number;
    }

    if(TYPE(parser) == TOKEN_STRING)
        return parser_parse_string(parser);

    bool is_negative = parser_match(parser,TOKEN_MINUS);
    if(TYPE(parser) != TOKEN_INTEGER && TYPE(parser) != TOKEN_FLOAT)
        parser_error_expected(parser,"nombre ou chaîne");

    ast_t *number = parser_parse_number(parser);
    if(is_negative)
        number->number_value = -number->number_value;
    return number;
}

static bool parser_enum_same_value(ast_t *a, ast_t *b){
    if(a->type != b->type)
        return false;
    if(a->type == AST_NUMBER)
        return a->number_value == b->number_value;
    return a->string_lenght == b->string_lenght &&
        memcmp(a->string_value,b->string_value,(size_t)a->string_lenght) == 0;
}

static void parser_check_enum_item(parser_t *parser, ast_t *enumeration, ast_t *item){
    for(int i = 0; i < enumeration->struct_definition_item->Size; i++){
        ast_t *other = List_Get(enumeration->struct_definition_item,i);

        if(strcmp(other->variable_name,item->variable_name) == 0){
            error_syntax(parser->lexer->fileName,item->line,item->colone,
                "`%s` est déjà dans l'énumération, à la ligne %d",item->variable_name,other->line);
        }
        if(parser_enum_same_value(other,item)){
            error_syntax(parser->lexer->fileName,item->line,item->colone,
                "`%s` a la même valeur que `%s`",item->variable_name,other->variable_name);
        }
    }
}

static ast_t *parser_parse_enum_item(parser_t *parser, ast_t *previous){
    int line = parser->current.line;
    int colone = parser->current.colone;

    char *name = parser_eat_id(parser);
    ast_t *item = parser_parse_enum_value(parser,previous);
    item->variable_name = name;
    item->line = line;
    item->colone = colone;
    return item;
}

// enum Nom { A, B = 5, C = "texte" }
static ast_t *parser_parse_enum_definition(parser_t *parser){
    ast_t *enumeration = parser_new_node(parser,AST_ENUM_DEFINITION);
    parser_advance(parser);
    enumeration->struct_definition_name = parser_eat_id(parser);
    enumeration->struct_definition_item = newList();

    ast_t *previous = NULL;
    parser_eat(parser,TOKEN_LBRACKET);
    while(TYPE(parser) != TOKEN_RBRACKET){
        ast_t *item = parser_parse_enum_item(parser,previous);
        parser_check_enum_item(parser,enumeration,item);
        List_Append(enumeration->struct_definition_item,item);
        previous = item;
        if(!parser_match(parser,TOKEN_COMA))
            break;
    }
    if(previous == NULL)
        parser_error_here(parser,"une énumération contient au moins une valeur");
    parser_eat(parser,TOKEN_RBRACKET);

    return enumeration;
}


//                          ===================================== $CONTROLE =============================================


static ast_t *parser_parse_return(parser_t *parser){
    if(parser->function_depth == 0)
        parser_error_here(parser,"`return` en dehors d'une fonction");

    ast_t *ast_return = parser_new_node(parser,AST_RETURN);
    parser_advance(parser);

    // Un `return` seul sur sa ligne ne retourne rien.
    bool has_value = TYPE(parser) != TOKEN_SEMI && TYPE(parser) != TOKEN_RBRACKET &&
        TYPE(parser) != TOKEN_EOF && !parser->current.newline_before;

    if(has_value)
        ast_return->return_expr = parser_parse_expr(parser);

    return ast_return;
}

static ast_t *parser_parse_if(parser_t *parser){
    ast_t *ast_if = parser_new_node(parser,AST_IF);
    parser_advance(parser);

    ast_if->if_expr = parser_parse_expr(parser);
    ast_if->if_body = parser_parse_block(parser);

    if(parser_match(parser,TOKEN_ELSE)){
        if(TYPE(parser) == TOKEN_IF)
            ast_if->if_other = parser_parse_if(parser);
        else
            ast_if->else_body = parser_parse_block(parser);
    }

    return ast_if;
}

// Deux valeurs écrites à l'identique : le deuxième `case` ne pourrait jamais servir.
static bool parser_same_case_value(ast_t *a, ast_t *b){
    if(a->type != b->type)
        return false;

    switch(a->type){
        case AST_NONE: return true;
        case AST_BOOL: return a->bool_value == b->bool_value;
        case AST_CHAR: return a->char_value == b->char_value;
        case AST_NUMBER:
        case AST_STRING: return parser_enum_same_value(a,b);
        case AST_OBJ_ACCESS:
            return a->left->type == AST_VARIABLE && b->left->type == AST_VARIABLE &&
                strcmp(a->left->variable_name,b->left->variable_name) == 0 &&
                strcmp(a->variable_name,b->variable_name) == 0;
        default: return false;
    }
}

static void parser_check_case_value(parser_t *parser, list_t *values, ast_t *value){
    for(int i = 0; i < values->Size; i++){
        ast_t *other = List_Get(values,i);
        if(parser_same_case_value(other,value)){
            error_syntax(parser->lexer->fileName,value->line,value->colone,
                "cette valeur est déjà testée à la ligne %d",other->line);
        }
    }
}

// case a, b { }
static ast_t *parser_parse_case(parser_t *parser, ast_t *match){
    ast_t *ast_case = parser_new_node(parser,AST_CASE);
    ast_case->list_compound = newList();
    parser_advance(parser);

    do{
        ast_t *value = parser_parse_expr(parser);
        for(int i = 0; i < match->list_compound->Size; i++)
            parser_check_case_value(parser,((ast_t*)List_Get(match->list_compound,i))->list_compound,value);
        parser_check_case_value(parser,ast_case->list_compound,value);
        List_Append(ast_case->list_compound,value);
    }while(parser_match(parser,TOKEN_COMA));

    ast_case->if_body = parser_parse_block(parser);
    return ast_case;
}

// match sujet { case a { } case b, c { } else { } }
static ast_t *parser_parse_match(parser_t *parser){
    ast_t *match = parser_new_node(parser,AST_MATCH);
    parser_advance(parser);

    match->if_expr = parser_parse_expr(parser);
    match->list_compound = newList();

    parser_eat(parser,TOKEN_LBRACKET);
    while(true){
        if(parser_match(parser,TOKEN_SEMI))
            continue;
        if(TYPE(parser) != TOKEN_CASE)
            break;
        List_Append(match->list_compound,parser_parse_case(parser,match));
    }

    if(match->list_compound->Size == 0)
        parser_error_here(parser,"un `match` contient au moins un `case`");

    if(parser_match(parser,TOKEN_ELSE)){
        match->else_body = parser_parse_block(parser);
        while(parser_match(parser,TOKEN_SEMI)){ }
        if(TYPE(parser) == TOKEN_CASE)
            parser_error_here(parser,"`else` se place après le dernier `case`");
    }
    parser_eat(parser,TOKEN_RBRACKET);

    return match;
}

static ast_t *parser_parse_while(parser_t *parser){
    ast_t *ast_while = parser_new_node(parser,AST_WHILE);
    parser_advance(parser);

    ast_while->while_expr = parser_parse_expr(parser);

    parser->loop_depth += 1;
    ast_while->while_body = parser_parse_block(parser);
    parser->loop_depth -= 1;

    return ast_while;
}

static ast_t *parser_parse_assignement(parser_t *parser);

// for init ; condition ; action, action { }     (chaque partie peut être vide)
/**
 * @brief for var a in c { }  et  for var a, b in c { }
 *        Les variables sont déjà lues : `var a, b` commence aussi un `for` classique.
 */
static ast_t *parser_parse_for_in(parser_t *parser, ast_t *ast_for){
    ast_t *first = ast_for->for_init;
    ast_t *second = first->left;

    if(first->variable_definition_value != NULL || (second != NULL && second->variable_definition_value != NULL))
        parser_error_here(parser,"les variables de `for ... in` ne reçoivent pas de valeur");
    if(second != NULL && second->left != NULL)
        parser_error_here(parser,"`for ... in` prend une ou deux variables");

    ast_for->type = AST_FOR_IN;
    parser_advance(parser);
    ast_for->for_condition = parser_parse_expr(parser);

    parser->loop_depth += 1;
    ast_for->for_body = parser_parse_block(parser);
    parser->loop_depth -= 1;

    return ast_for;
}

static ast_t *parser_parse_for(parser_t *parser){
    ast_t *ast_for = parser_new_node(parser,AST_FOR);
    parser_advance(parser);

    if(TYPE(parser) != TOKEN_SEMI){
        ast_for->for_init = TYPE(parser) == TOKEN_VAR ?
            parser_parse_variable_definition(parser) : parser_parse_assignement(parser);
    }

    if(TYPE(parser) == TOKEN_IN && ast_for->for_init->type == AST_VARIABLE_DEFINITION)
        return parser_parse_for_in(parser,ast_for);

    parser_eat(parser,TOKEN_SEMI);

    if(TYPE(parser) != TOKEN_SEMI)
        ast_for->for_condition = parser_parse_expr(parser);
    parser_eat(parser,TOKEN_SEMI);

    ast_for->for_solve = parser_new_node(parser,AST_COMPOUND);
    ast_for->for_solve->list_compound = newList();
    if(TYPE(parser) != TOKEN_LBRACKET){
        do{
            List_Append(ast_for->for_solve->list_compound,parser_parse_assignement(parser));
        }while(parser_match(parser,TOKEN_COMA));
    }

    parser->loop_depth += 1;
    ast_for->for_body = parser_parse_block(parser);
    parser->loop_depth -= 1;

    return ast_for;
}

// try { } catch e { } finally { }    (catch ou finally, ou les deux)
static ast_t *parser_parse_try(parser_t *parser){
    ast_t *ast_try = parser_new_node(parser,AST_TRY);
    parser_advance(parser);
    ast_try->if_body = parser_parse_block(parser);

    if(parser_match(parser,TOKEN_CATCH)){
        bool parenthesis = parser_match(parser,TOKEN_LPARENT);
        if(TYPE(parser) == TOKEN_ID)
            ast_try->variable_name = parser_eat_id(parser);
        if(parenthesis)
            parser_eat(parser,TOKEN_RPARENT);
        ast_try->if_other = parser_parse_block(parser);
    }

    if(parser_match(parser,TOKEN_FINALLY))
        ast_try->else_body = parser_parse_block(parser);

    if(ast_try->if_other == NULL && ast_try->else_body == NULL)
        parser_error_expected(parser,"catch");

    return ast_try;
}

// throw valeur : la valeur doit commencer sur la même ligne
static ast_t *parser_parse_throw(parser_t *parser){
    ast_t *ast_throw = parser_new_node(parser,AST_THROW);
    parser_advance(parser);
    if(parser->current.newline_before || TYPE(parser) == TOKEN_RBRACKET ||
       TYPE(parser) == TOKEN_SEMI || TYPE(parser) == TOKEN_EOF)
        parser_error_here(parser,"`throw` attend une valeur sur la même ligne");
    ast_throw->return_expr = parser_parse_expr(parser);
    return ast_throw;
}

static ast_t *parser_parse_loop_jump(parser_t *parser, ast_type type){
    if(parser->loop_depth == 0)
        parser_error_here(parser,"`break` et `continue` s'utilisent dans une boucle");

    ast_t *jump = parser_new_node(parser,type);
    parser_advance(parser);
    return jump;
}


//                          ===================================== $MODULES ==============================================


// a.b.c devient "a/b/c.cf"
static void parser_parse_include_path(parser_t *parser, ast_t *include){
    if(TYPE(parser) == TOKEN_STRING){
        allowChar(&include->variable_name,VALUE(parser));
        parser_advance(parser);
        return;
    }

    if(TYPE(parser) != TOKEN_ID)
        parser_error_expected(parser,"chemin");

    buffer_t path;
    newBuffer(&path);
    Buffer_Append_Str(&path,VALUE(parser));
    parser_advance(parser);

    while(parser_match(parser,TOKEN_DOT)){
        if(TYPE(parser) != TOKEN_ID)
            parser_error_expected(parser,"identifiant");
        Buffer_Append_Char(&path,'/');
        Buffer_Append_Str(&path,VALUE(parser));
        parser_advance(parser);
    }

    Buffer_Append_Str(&path,".cf");
    include->variable_name = path.data;
}

static ast_t *parser_parse_name(parser_t *parser){
    ast_t *name = parser_new_node(parser,AST_VARIABLE);
    name->variable_name = parser_eat_id(parser);
    return name;
}

// [a, b, c]
static list_t *parser_parse_name_list(parser_t *parser){
    list_t *names = newList();

    parser_eat(parser,TOKEN_LBRACE);
    if(TYPE(parser) != TOKEN_RBRACE){
        do{
            List_Append(names,parser_parse_name(parser));
        }while(parser_match(parser,TOKEN_COMA));
    }
    parser_eat(parser,TOKEN_RBRACE);

    return names;
}

// from chemin import *   /   from chemin import a   /   from @"lib.so" import [a, b]
static ast_t *parser_parse_include(parser_t *parser){
    ast_t *include = parser_new_node(parser,AST_INCLUDE);
    parser_advance(parser);

    include->is_dll = parser_match(parser,TOKEN_AT_SIGN);
    parser_parse_include_path(parser,include);
    parser_eat(parser,TOKEN_IMPORT);

    if(parser_match(parser,TOKEN_MULT)){
        include->is_import_all = true;
    }else if(TYPE(parser) == TOKEN_LBRACE){
        include->list_compound = parser_parse_name_list(parser);
    }else{
        include->list_compound = newList();
        List_Append(include->list_compound,parser_parse_name(parser));
    }

    return include;
}

/**
 * @brief import os  /  import geometrie.formes  /  import "outils.cf" as outils
 *        Le module entier arrive dans un map : os.lire("a.txt")
 */
static ast_t *parser_parse_import(parser_t *parser){
    ast_t *include = parser_new_node(parser,AST_INCLUDE);
    parser_advance(parser);
    include->is_namespace = true;

    bool is_string = TYPE(parser) == TOKEN_STRING;
    char *last = NULL;
    parser_parse_include_path(parser,include);

    if(TYPE(parser) == TOKEN_ID && strcmp(VALUE(parser),"as") == 0 && !parser->current.newline_before){
        parser_advance(parser);
        include->variable_definition_name = parser_eat_id(parser);
    }else if(is_string){
        parser_error_expected(parser,"as");
    }else{
        // import a.b.c donne le nom c
        const char *path = include->variable_name;
        const char *slash = strrchr(path,'/');
        const char *start = slash != NULL ? slash + 1 : path;
        allowChar(&last,start);
        last[strlen(last) - 3] = '\0';
        include->variable_definition_name = last;
    }

    return include;
}

// export :: [a, b]
static ast_t *parser_parse_export(parser_t *parser){
    if(parser->block_depth > 0)
        parser_error_here(parser,"`export` s'utilise seulement au début du fichier, hors d'un bloc");

    ast_t *export = parser_new_node(parser,AST_EXPORT);
    parser_advance(parser);
    parser_eat(parser,TOKEN_DOUBLE_COLON);
    export->list_compound = parser_parse_name_list(parser);
    return export;
}


//                          ===================================== $INSTRUCTIONS =========================================


static bool parser_is_assign_target(ast_t *node){
    return node->type == AST_VARIABLE || node->type == AST_OBJ_ACCESS || node->type == AST_LIST_ACCESS;
}

static bool parser_get_assign_op(TokenEnum type, TokenEnum *op){
    switch(type){
        case TOKEN_EQUAL: *op = TOKEN_EQUAL; return true;
        case TOKEN_PLUS_EQUAL: *op = TOKEN_PLUS; return true;
        case TOKEN_MINUS_EQUAL: *op = TOKEN_MINUS; return true;
        case TOKEN_MULT_EQUAL: *op = TOKEN_MULT; return true;
        case TOKEN_DIV_EQUAL: *op = TOKEN_DIV; return true;
        case TOKEN_MODULO_EQUAL: *op = TOKEN_MODULO; return true;
        default: return false;
    }
}

// expression   ou   cible = expression   ou   cible += expression
static ast_t *parser_parse_assignement(parser_t *parser){
    ast_t *value = parser_parse_expr(parser);
    TokenEnum op;

    if(!parser_get_assign_op(TYPE(parser),&op))
        return value;

    if(!parser_is_assign_target(value))
        parser_error_here(parser,"on ne peut pas affecter une valeur à cette expression");

    ast_t *assign = parser_new_node(parser,AST_ASSIGNEMENT);
    parser_advance(parser);
    assign->op = op;
    assign->assignement_left = value;
    assign->assignement_value = parser_parse_expr(parser);

    return assign;
}

static ast_t *parser_parse_statment(parser_t *parser){
    switch(TYPE(parser)){
        case TOKEN_VAR:
        case TOKEN_CONST: return parser_parse_variable_definition(parser);
        case TOKEN_FUNC: return parser_parse_function_definition(parser);
        case TOKEN_STRUCT: return parser_parse_struct_definition(parser);
        case TOKEN_ENUM: return parser_parse_enum_definition(parser);
        case TOKEN_RETURN: return parser_parse_return(parser);
        case TOKEN_IF: return parser_parse_if(parser);
        case TOKEN_MATCH: return parser_parse_match(parser);
        case TOKEN_WHILE: return parser_parse_while(parser);
        case TOKEN_FOR: return parser_parse_for(parser);
        case TOKEN_BREAK: return parser_parse_loop_jump(parser,AST_BREAK);
        case TOKEN_CONTINUE: return parser_parse_loop_jump(parser,AST_CONTINUE);
        case TOKEN_FROM: return parser_parse_include(parser);
        case TOKEN_IMPORT: return parser_parse_import(parser);
        case TOKEN_TRY: return parser_parse_try(parser);
        case TOKEN_THROW: return parser_parse_throw(parser);
        case TOKEN_EXPORT: return parser_parse_export(parser);
        default: return parser_parse_assignement(parser);
    }
}

static bool parser_is_definition(ast_t *node){
    return node->type == AST_VARIABLE_DEFINITION || node->type == AST_FUNCTION_DEFINITION ||
        node->type == AST_STRUCT_DEFINITION || node->type == AST_ENUM_DEFINITION || node->type == AST_INCLUDE;
}

/**
 * @brief les instructions, jusqu'à `}` ou la fin du fichier
 */
static ast_t *parser_parse_statments(parser_t *parser){
    ast_t *block = parser_new_node(parser,AST_COMPOUND);
    block->list_compound = newList();

    while(TYPE(parser) != TOKEN_RBRACKET && TYPE(parser) != TOKEN_EOF){
        if(parser_match(parser,TOKEN_SEMI))
            continue;

        ast_t *child = parser_parse_statment(parser);
        block->has_definition = block->has_definition || parser_is_definition(child);
        List_Append(block->list_compound,child);
    }

    return block;
}

static ast_t *parser_parse_block(parser_t *parser){
    parser_check_depth(parser);

    parser_eat(parser,TOKEN_LBRACKET);
    parser->block_depth += 1;
    ast_t *block = parser_parse_statments(parser);
    parser->block_depth -= 1;
    parser_eat(parser,TOKEN_RBRACKET);

    return block;
}

ast_t *parser_parse(lexer_t *lexer){
    parser_t parser;
    newParser(&parser,lexer);

    ast_t *node = parser_parse_statments(&parser);
    if(TYPE(&parser) != TOKEN_EOF)
        parser_error_here(&parser,"`}` en trop");

    freeParser(&parser);
    return node;
}

ast_t *parser_parse_one(lexer_t *lexer){
    parser_t parser;
    newParser(&parser,lexer);

    ast_t *node = parser_parse_expr(&parser);
    if(TYPE(&parser) != TOKEN_EOF)
        parser_error_expected(&parser,"fin de l'expression");

    freeParser(&parser);
    return node;
}
