/**
 * @file http.c
 * @brief le module `http` de la VM : un serveur HTTP/1.1, un routeur et un client.
 *        La même interface que src/http.c.
 *
 *      import http
 *
 *      var app = http.router()
 *      app.get("/users/:id", async lfunc(req) {
 *          await sleep(10)
 *          return http.json({ id: req.params.id })
 *      })
 *      var serveur = http.serve(8080, app)
 *
 *      var reponse = await http.fetch("http://127.0.0.1:8080/users/4")
 *      println(reponse.status, " ", reponse.json().id)
 *
 * [NOTE]
 *      Une native ne peut pas attendre : chaque connexion est donc une petite
 *      machine à états, menée par la boucle d'événements (async_watch). Les
 *      octets arrivent quand ils veulent, la lecture reprend là où elle
 *      s'était arrêtée.
 *
 *          serveur : lire la tête -> lire le corps -> gestionnaire -> écrire -> ...
 *          fetch   : se connecter -> écrire -> lire la tête -> lire le corps
 *
 *      Le gestionnaire tourne dans sa propre fibre (vm_spawn) : il peut
 *      attendre (await) sans bloquer les autres clients. Son résultat revient
 *      par promise_on_settle.
 *
 *      Une connexion est un ObjGeneric : la surveillance de son descripteur la
 *      garde en vie pendant qu'elle attend des octets, la réaction sur la
 *      promesse du gestionnaire pendant qu'il travaille.
 *
 *      Avec -DCEFLO_TLS (OpenSSL), fetch parle aussi https:// et serve accepte
 *      { tls: { cert, key } }.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>

#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#ifdef CEFLO_TLS
    #include <signal.h>
    #include <openssl/ssl.h>
    #include <openssl/err.h>
    #include <openssl/x509v3.h>
#endif

#include "ceflo.h"
#include "async.h"
#include "str.h"
#include "common.h"
#include "memory.h"

// macOS n'a ni SOCK_CLOEXEC ni MSG_NOSIGNAL : SIGPIPE y est coupé par SO_NOSIGPIPE.
#ifndef SOCK_CLOEXEC
    #define SOCK_CLOEXEC 0
#endif
#ifndef MSG_NOSIGNAL
    #define MSG_NOSIGNAL 0
#endif

#define HTTP_HEAD_MAX (64 * 1024)
#define HTTP_BODY_MAX (32 * 1024 * 1024)
#define HTTP_IDLE_TIMEOUT 5000.0         // une connexion keep-alive sans nouvelle requête
#define HTTP_READ_TIMEOUT 30000.0
#define HTTP_FETCH_TIMEOUT 30000.0

#define TEXT_PLAIN "text/plain; charset=utf-8"


//                          ===================================== $OUTILS ==============================================


static void http_release_buffer(VM *vm, void *pointer){
    (void)vm;
    Buffer_Free(pointer);
}

static void http_set_nonblocking(int fd){
    int flags = fcntl(fd,F_GETFL,0);
    fcntl(fd,F_SETFL,flags | O_NONBLOCK);
    #ifdef SO_NOSIGPIPE
        int yes = 1;
        setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));
    #endif
}

static Value http_text(VM *vm, const char *text, size_t length){
    return OBJ_VAL(string_new(vm,text != NULL ? text : "",(int)length));
}

static Value http_cstring(VM *vm, const char *text){
    return http_text(vm,text,strlen(text));
}

static Value map_get_name(VM *vm, Value map, const char *name){
    Value value;
    if(!IS_MAP(map) || !map_get(AS_MAP(map),OBJ_VAL(string_from(vm,name)),&value))
        return UNDEFINED_VAL;
    return value;
}

static void map_set_name(VM *vm, Value map, const char *name, Value value){
    map_set(vm,AS_MAP(map),OBJ_VAL(string_from(vm,name)),value);
}

static const char *http_reason(int status){
    switch(status){
        case 100: return "Continue";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default: return status < 300 ? "OK" : (status < 400 ? "Redirect" : (status < 500 ? "Client Error" : "Server Error"));
    }
}

static int http_hex_digit(char carac){
    if(carac >= '0' && carac <= '9') return carac - '0';
    if(carac >= 'a' && carac <= 'f') return carac - 'a' + 10;
    if(carac >= 'A' && carac <= 'F') return carac - 'A' + 10;
    return -1;
}

// "a%20b+c" donne "a b c" (avec plus_is_space)
static Value http_decode(VM *vm, const char *text, size_t length, bool plus_is_space){
    buffer_t buffer;
    newBuffer(&buffer);
    for(size_t i = 0; i < length; i++){
        if(text[i] == '%' && i + 2 < length &&
           http_hex_digit(text[i + 1]) >= 0 && http_hex_digit(text[i + 2]) >= 0){
            Buffer_Append_Char(&buffer,(char)(http_hex_digit(text[i + 1]) * 16 + http_hex_digit(text[i + 2])));
            i += 2;
        }else if(text[i] == '+' && plus_is_space){
            Buffer_Append_Char(&buffer,' ');
        }else{
            Buffer_Append_Char(&buffer,text[i]);
        }
    }
    Value result = http_text(vm,buffer.data,buffer.size);
    Buffer_Free(&buffer);
    return result;
}

static void http_encode_into(buffer_t *buffer, const char *text, size_t length){
    static const char hex[] = "0123456789ABCDEF";
    for(size_t i = 0; i < length; i++){
        unsigned char carac = (unsigned char)text[i];
        if(isalnum(carac) || carac == '-' || carac == '_' || carac == '.' || carac == '~'){
            Buffer_Append_Char(buffer,(char)carac);
        }else{
            Buffer_Append_Char(buffer,'%');
            Buffer_Append_Char(buffer,hex[carac >> 4]);
            Buffer_Append_Char(buffer,hex[carac & 15]);
        }
    }
}

// "a=1&b=x%20y" donne { a: "1", b: "x y" }
static Value http_parse_query(VM *vm, const char *text, size_t length){
    Value query = OBJ_VAL(map_new(vm));
    size_t start = 0;
    while(start < length){
        const char *amp = memchr(text + start,'&',length - start);
        size_t end = amp != NULL ? (size_t)(amp - text) : length;
        if(end > start){
            const char *equal = memchr(text + start,'=',end - start);
            size_t key_end = equal != NULL ? (size_t)(equal - text) : end;
            Value key = http_decode(vm,text + start,key_end - start,true);
            Value value = equal != NULL ? http_decode(vm,text + key_end + 1,end - key_end - 1,true) : http_cstring(vm,"");
            map_set(vm,AS_MAP(query),key,value);
        }
        start = end + 1;
    }
    return query;
}

static const char *http_header(VM *vm, Value headers, const char *name){
    Value value = map_get_name(vm,headers,name);
    return IS_STRING(value) ? AS_CSTRING(value) : NULL;
}

static bool http_header_has(VM *vm, Value headers, const char *name, const char *word){
    const char *value = http_header(vm,headers,name);
    if(value == NULL)
        return false;
    size_t size = strlen(word);
    for(const char *cursor = value; *cursor != '\0'; cursor++){
        if(strncasecmp(cursor,word,size) == 0)
            return true;
    }
    return false;
}

static bool http_headers_contain(Value headers, const char *name){
    if(!IS_MAP(headers))
        return false;
    ObjMap *map = AS_MAP(headers);
    for(int i = 0; i < map->size; i++){
        Value key = map->entries[i].key;
        if(IS_STRING(key) && strcasecmp(AS_CSTRING(key),name) == 0)
            return true;
    }
    return false;
}

static void http_write_headers(VM *vm, buffer_t *out, Value headers){
    if(!IS_MAP(headers))
        return;
    ObjMap *map = AS_MAP(headers);
    for(int i = 0; i < map->size; i++){
        if(IS_UNDEFINED(map->entries[i].key) || IS_NONE(map->entries[i].value))
            continue;
        vm_value_to_buffer(vm,out,map->entries[i].key);
        Buffer_Append_Str(out,": ");
        vm_value_to_buffer(vm,out,map->entries[i].value);
        Buffer_Append_Str(out,"\r\n");
        map = AS_MAP(headers);
    }
}

/**
 * @brief le corps d'une réponse ou d'une requête : un texte tel quel, sinon son JSON
 *        (et alors un Content-Type JSON s'il n'y en a pas)
 */
static const char *http_body_text(VM *vm, Value body, buffer_t *out){
    if(IS_NONE(body) || IS_UNDEFINED(body))
        return NULL;
    if(IS_STRING(body)){
        Buffer_Append(out,AS_CSTRING(body),(size_t)AS_STRING(body)->length);
        return TEXT_PLAIN;
    }
    json_write(vm,out,body,NULL);
    return "application/json; charset=utf-8";
}


//                          ===================================== $REPONSES ==============================================


static bool http_is_response_map(VM *vm, Value value){
    if(!IS_MAP(value))
        return false;
    Value status = map_get_name(vm,value,"status");
    return IS_NUMBER(status) || !IS_UNDEFINED(map_get_name(vm,value,"body"));
}

static Value http_make_response(VM *vm, int status, const char *content_type, Value body){
    Value response = OBJ_VAL(map_new(vm));
    map_set_name(vm,response,"status",NUMBER_VAL(status));
    Value headers = OBJ_VAL(map_new(vm));
    if(content_type != NULL)
        map_set_name(vm,headers,"Content-Type",http_cstring(vm,content_type));
    map_set_name(vm,response,"headers",headers);
    map_set_name(vm,response,"body",body);
    return response;
}

static int http_status_arg(VM *vm, const char *name, Value *args, int argc, int index, int fallback){
    if(argc <= index)
        return fallback;
    native_check_type(vm,name,args[index],"number");
    return (int)AS_NUMBER(args[index]);
}

// json(valeur) ou json(valeur, 201)
static Value http_json(VM *vm, int argc, Value *args){
    if(argc != 1 && argc != 2)
        vm_error(vm,"`json` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    buffer_t buffer;
    newBuffer(&buffer);
    vm_hold(vm,http_release_buffer,&buffer);
    json_write(vm,&buffer,args[0],NULL);
    vm_drop(vm);
    Value body = http_text(vm,buffer.data,buffer.size);
    Buffer_Free(&buffer);
    return http_make_response(vm,http_status_arg(vm,"json",args,argc,1,200),"application/json; charset=utf-8",body);
}

static Value http_text_response(VM *vm, const char *name, Value *args, int argc, const char *type){
    if(argc != 1 && argc != 2)
        vm_error(vm,"`%s` prend 1 ou 2 arguments, mais en reçoit %d",name,argc);
    native_check_type(vm,name,args[0],"str");
    return http_make_response(vm,http_status_arg(vm,name,args,argc,1,200),type,args[0]);
}

static Value http_text_native(VM *vm, int argc, Value *args){
    return http_text_response(vm,"text",args,argc,TEXT_PLAIN);
}

static Value http_html(VM *vm, int argc, Value *args){
    return http_text_response(vm,"html",args,argc,"text/html; charset=utf-8");
}

// redirect("/ailleurs") ou redirect("/ailleurs", 301)
static Value http_redirect(VM *vm, int argc, Value *args){
    if(argc != 1 && argc != 2)
        vm_error(vm,"`redirect` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    native_check_type(vm,"redirect",args[0],"str");
    Value response = http_make_response(vm,http_status_arg(vm,"redirect",args,argc,1,302),NULL,http_cstring(vm,""));
    map_set_name(vm,map_get_name(vm,response,"headers"),"Location",args[0]);
    return response;
}

static const char *http_mime_type(const char *path){
    static const struct { const char *extension; const char *type; } types[] = {
        {".html","text/html; charset=utf-8"},
        {".htm","text/html; charset=utf-8"},
        {".css","text/css; charset=utf-8"},
        {".js","text/javascript; charset=utf-8"},
        {".json","application/json; charset=utf-8"},
        {".txt",TEXT_PLAIN},
        {".cf",TEXT_PLAIN},
        {".md","text/markdown; charset=utf-8"},
        {".svg","image/svg+xml"},
        {".png","image/png"},
        {".jpg","image/jpeg"},
        {".jpeg","image/jpeg"},
        {".gif","image/gif"},
        {".webp","image/webp"},
        {".ico","image/x-icon"},
        {".pdf","application/pdf"},
        {".wasm","application/wasm"},
        {".woff2","font/woff2"},
    };
    const char *dot = strrchr(path,'.');
    if(dot != NULL){
        for(size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++){
            if(strcasecmp(dot,types[i].extension) == 0)
                return types[i].type;
        }
    }
    return "application/octet-stream";
}

static Value http_not_found(VM *vm){
    return http_make_response(vm,404,TEXT_PLAIN,http_cstring(vm,"introuvable"));
}

static Value http_file_response(VM *vm, const char *path){
    struct stat info;
    char *content = stat(path,&info) == 0 && S_ISREG(info.st_mode) ? readFile(path) : NULL;
    if(content == NULL)
        return http_not_found(vm);

    Value body = http_text(vm,content,(size_t)info.st_size);
    free(content);
    return http_make_response(vm,200,http_mime_type(path),body);
}

// file("public/index.html") : le fichier avec son Content-Type, ou une réponse 404
static Value http_file(VM *vm, int argc, Value *args){
    native_check_args(vm,"file",argc,1);
    native_check_type(vm,"file",args[0],"str");
    return http_file_response(vm,AS_CSTRING(args[0]));
}

/**
 * @brief le gestionnaire de static(dossier) : le fichier du chemin demandé, dans ce dossier.
 *        Avec une route "/public/" suivie d'une étoile, le chemin est ce que capture l'étoile.
 *        Un `..` ne sort jamais du dossier, et un dossier donne son index.html.
 */
static Value http_static_handler(VM *vm, int argc, Value *args){
    native_check_args(vm,"static",argc,1);
    Value request = args[0];
    Value root = args[-1];
    if(!IS_MAP(request))
        vm_error(vm,"`static` attend une requête (un map), pas %s",value_type_name(request));

    Value params = map_get_name(vm,request,"params");
    Value wanted = IS_MAP(params) ? map_get_name(vm,params,"*") : UNDEFINED_VAL;
    if(!IS_STRING(wanted))
        wanted = map_get_name(vm,request,"path");
    const char *path = IS_STRING(wanted) ? AS_CSTRING(wanted) : "";

    buffer_t full;
    newBuffer(&full);
    Buffer_Append(&full,AS_CSTRING(root),(size_t)AS_STRING(root)->length);

    // Chaque morceau du chemin est ajouté seul : `..` et `.` sont refusés.
    bool refused = IS_STRING(wanted) && strlen(path) != (size_t)AS_STRING(wanted)->length;
    const char *cursor = path;
    while(*cursor != '\0' && !refused){
        while(*cursor == '/')
            cursor++;
        size_t size = strcspn(cursor,"/");
        if(size == 0)
            break;
        if((size == 1 && cursor[0] == '.') || (size == 2 && cursor[0] == '.' && cursor[1] == '.') || memchr(cursor,'\\',size) != NULL)
            refused = true;
        Buffer_Append_Char(&full,'/');
        Buffer_Append(&full,cursor,size);
        cursor += size;
    }
    Buffer_Append_Char(&full,'\0');
    full.size -= 1;

    struct stat info;
    if(!refused && stat(full.data,&info) == 0 && S_ISDIR(info.st_mode)){
        Buffer_Append_Str(&full,"/index.html");
        Buffer_Append_Char(&full,'\0');
    }

    Value response = refused ? http_not_found(vm) : http_file_response(vm,full.data);
    Buffer_Free(&full);
    return response;
}

// static("public") : un gestionnaire qui sert les fichiers du dossier
static Value http_static(VM *vm, int argc, Value *args){
    native_check_args(vm,"static",argc,1);
    native_check_type(vm,"static",args[0],"str");
    Value native = OBJ_VAL(native_new(vm,"static",&http_static_handler));
    return OBJ_VAL(bound_method_new(vm,args[0],native));
}

static Value http_encode(VM *vm, int argc, Value *args){
    native_check_args(vm,"encode",argc,1);
    native_check_type(vm,"encode",args[0],"str");
    buffer_t buffer;
    newBuffer(&buffer);
    http_encode_into(&buffer,AS_CSTRING(args[0]),(size_t)AS_STRING(args[0])->length);
    Value result = http_text(vm,buffer.data,buffer.size);
    Buffer_Free(&buffer);
    return result;
}

static Value http_decode_native(VM *vm, int argc, Value *args){
    native_check_args(vm,"decode",argc,1);
    native_check_type(vm,"decode",args[0],"str");
    return http_decode(vm,AS_CSTRING(args[0]),(size_t)AS_STRING(args[0])->length,false);
}

// parse_query("a=1&b=2") : { a: "1", b: "2" }
static Value http_parse_query_native(VM *vm, int argc, Value *args){
    native_check_args(vm,"parse_query",argc,1);
    native_check_type(vm,"parse_query",args[0],"str");
    const char *text = AS_CSTRING(args[0]);
    size_t length = (size_t)AS_STRING(args[0])->length;
    if(length > 0 && text[0] == '?'){
        text += 1;
        length -= 1;
    }
    return http_parse_query(vm,text,length);
}

// req.json() et reponse.json() : le corps lu comme du JSON
static Value http_body_json(VM *vm, int argc, Value *args){
    native_check_args(vm,"json",argc,0);
    Value body = args[-1];
    if(!IS_STRING(body))
        return NONE_VAL;
    return json_parse_text(vm,AS_CSTRING(body),AS_STRING(body)->length);
}

static Value http_json_method(VM *vm, Value body){
    Value native = OBJ_VAL(native_new(vm,"json",&http_body_json));
    return OBJ_VAL(bound_method_new(vm,body,native));
}

/**
 * @brief la réponse d'un gestionnaire, prête à partir : status, en-têtes, corps.
 *        args : le résultat, HEAD (bool), keep-alive (bool). Appelée par vm_try_call :
 *        un corps qui ne s'écrit pas en JSON est une erreur rattrapée.
 */
static Value http_serialize(VM *vm, int argc, Value *args){
    (void)argc;
    Value result = args[0];
    bool head_only = AS_BOOL(args[1]);
    bool keep_alive = AS_BOOL(args[2]);

    int status = 200;
    Value headers = NONE_VAL;
    Value body = result;

    if(IS_NONE(result)){
        status = 204;
    }else if(http_is_response_map(vm,result)){
        Value status_value = map_get_name(vm,result,"status");
        if(IS_NUMBER(status_value))
            status = (int)AS_NUMBER(status_value);
        headers = map_get_name(vm,result,"headers");
        body = map_get_name(vm,result,"body");
    }

    if(status < 100 || status > 999)
        status = 500;

    buffer_t content, out;
    newBuffer(&content);
    newBuffer(&out);
    vm_hold(vm,http_release_buffer,&content);
    vm_hold(vm,http_release_buffer,&out);
    const char *type = http_body_text(vm,body,&content);

    char line[128];
    snprintf(line,sizeof(line),"HTTP/1.1 %d %s\r\n",status,http_reason(status));
    Buffer_Append_Str(&out,line);
    http_write_headers(vm,&out,headers);
    if(type != NULL && !http_headers_contain(headers,"content-type")){
        Buffer_Append_Str(&out,"Content-Type: ");
        Buffer_Append_Str(&out,type);
        Buffer_Append_Str(&out,"\r\n");
    }
    if(!http_headers_contain(headers,"content-length") && status != 204 && status != 304){
        snprintf(line,sizeof(line),"Content-Length: %zu\r\n",content.size);
        Buffer_Append_Str(&out,line);
    }
    Buffer_Append_Str(&out,keep_alive ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n");
    if(!head_only && status != 204 && status != 304)
        Buffer_Append(&out,content.data,content.size);

    vm_drop(vm);
    vm_drop(vm);
    Value text = http_text(vm,out.data,out.size);
    Buffer_Free(&content);
    Buffer_Free(&out);
    return text;
}


//                          ===================================== $ROUTEUR ==============================================


/*
    Un routeur garde ses routes dans une liste : [ méthode , motif , gestionnaire , ... ]
    "/users/:id" capture un morceau, "/fichiers/" suivi de * capture tout le reste.
*/
typedef struct{
    Value routes;
    Value middlewares;  // appelés avant les routes : une réponse autre que none arrête la requête
    Value fallback;     // le gestionnaire quand rien ne correspond, ou NONE
}Router;

static void router_mark(VM *vm, void *pointer){
    Router *router = pointer;
    gc_mark_value(vm,router->routes);
    gc_mark_value(vm,router->middlewares);
    gc_mark_value(vm,router->fallback);
}

static void router_destroy(void *pointer){
    free(pointer);
}

static Value router_get(VM *v, Value self, int c, Value *a);
static Value router_post(VM *v, Value self, int c, Value *a);
static Value router_put(VM *v, Value self, int c, Value *a);
static Value router_patch(VM *v, Value self, int c, Value *a);
static Value router_delete(VM *v, Value self, int c, Value *a);
static Value router_all(VM *v, Value self, int c, Value *a);
static Value router_handle(VM *vm, Value self, int argc, Value *args);
static Value router_fallback(VM *vm, Value self, int argc, Value *args);
static Value router_use(VM *vm, Value self, int argc, Value *args);

static const NativeClassMethod router_methods[] = {
    {"use",&router_use},
    {"get",&router_get},
    {"post",&router_post},
    {"put",&router_put},
    {"patch",&router_patch},
    {"delete",&router_delete},
    {"all",&router_all},
    {"handle",&router_handle},
    {"fallback",&router_fallback},
    {NULL,NULL},
};

static const NativeClass router_class = {
    .name = "Router",
    .methods = router_methods,
    .mark = router_mark,
    .destroy = router_destroy,
};

static bool http_is_router(Value value){
    return IS_GENERIC(value) && AS_GENERIC(value)->klass == &router_class;
}

static Router *router_of(Value value){
    return AS_GENERIC(value)->pointer;
}

static bool http_is_callable(Value value){
    return IS_CLOSURE(value) || IS_NATIVE(value) || IS_BOUND_METHOD(value) || http_is_router(value);
}

static Value http_router(VM *vm, int argc, Value *args){
    (void)args;
    native_check_args(vm,"router",argc,0);
    Router *router = ceflo_alloc(sizeof(*router));
    router->routes = OBJ_VAL(list_new(vm));
    router->middlewares = OBJ_VAL(list_new(vm));
    router->fallback = NONE_VAL;
    return OBJ_VAL(generic_new_class(vm,&router_class,router));
}

static Value router_method(VM *vm, Value self, int argc, Value *args, const char *method){
    native_check_args(vm,method,argc,2);
    native_check_type(vm,method,args[0],"str");
    if(!http_is_callable(args[1]))
        vm_error(vm,"une route attend une fonction, pas %s",value_type_name(args[1]));

    Router *router = router_of(self);
    list_append(vm,AS_LIST(router->routes),http_cstring(vm,method));
    list_append(vm,AS_LIST(router->routes),args[0]);
    list_append(vm,AS_LIST(router->routes),args[1]);
    return self;
}

static Value router_get(VM *v, Value self, int c, Value *a){ return router_method(v,self,c,a,"GET"); }
static Value router_post(VM *v, Value self, int c, Value *a){ return router_method(v,self,c,a,"POST"); }
static Value router_put(VM *v, Value self, int c, Value *a){ return router_method(v,self,c,a,"PUT"); }
static Value router_patch(VM *v, Value self, int c, Value *a){ return router_method(v,self,c,a,"PATCH"); }
static Value router_delete(VM *v, Value self, int c, Value *a){ return router_method(v,self,c,a,"DELETE"); }
static Value router_all(VM *v, Value self, int c, Value *a){ return router_method(v,self,c,a,"*"); }

static Value router_fallback(VM *vm, Value self, int argc, Value *args){
    native_check_args(vm,"fallback",argc,1);
    if(!http_is_callable(args[0]))
        vm_error(vm,"`fallback` attend une fonction, pas %s",value_type_name(args[0]));
    router_of(self)->fallback = args[0];
    return self;
}

// use(f) : f(req) passe avant chaque route. Si elle retourne autre chose que none, c'est la réponse.
static Value router_use(VM *vm, Value self, int argc, Value *args){
    native_check_args(vm,"use",argc,1);
    if(!http_is_callable(args[0]))
        vm_error(vm,"`use` attend une fonction, pas %s",value_type_name(args[0]));
    list_append(vm,AS_LIST(router_of(self)->middlewares),args[0]);
    return self;
}

// Compare "/users/:id" à "/users/42". Retourne les paramètres, ou NONE si le chemin ne correspond pas.
static Value router_match(VM *vm, Value pattern_value, const char *path, size_t path_size){
    const char *pattern = AS_CSTRING(pattern_value);
    size_t pattern_size = (size_t)AS_STRING(pattern_value)->length;
    Value params = OBJ_VAL(map_new(vm));

    size_t p = 0, q = 0;
    while(true){
        while(p < pattern_size && pattern[p] == '/') p++;
        while(q < path_size && path[q] == '/') q++;

        if(p >= pattern_size)
            return q >= path_size ? params : NONE_VAL;

        size_t p_end = p;
        while(p_end < pattern_size && pattern[p_end] != '/') p_end++;

        if(pattern[p] == '*'){
            map_set_name(vm,params,"*",http_decode(vm,path + q,path_size - q,false));
            return params;
        }

        if(q >= path_size)
            return NONE_VAL;
        size_t q_end = q;
        while(q_end < path_size && path[q_end] != '/') q_end++;

        if(pattern[p] == ':'){
            Value name = http_text(vm,pattern + p + 1,p_end - p - 1);
            map_set(vm,AS_MAP(params),name,http_decode(vm,path + q,q_end - q,false));
        }else if(p_end - p != q_end - q || memcmp(pattern + p,path + q,p_end - p) != 0){
            return NONE_VAL;
        }
        p = p_end;
        q = q_end;
    }
}

/**
 * @brief le gestionnaire de la requête : la route qui correspond (req.params est rempli),
 *        le fallback, ou une réponse 405 / 404 toute prête. Ne lance jamais d'erreur.
 */
static Value router_find(VM *vm, Value self, Value request, bool *is_response){
    Router *router = router_of(self);
    Value method_value = map_get_name(vm,request,"method");
    Value path_value = map_get_name(vm,request,"path");
    const char *method = IS_STRING(method_value) ? AS_CSTRING(method_value) : "GET";
    const char *path = IS_STRING(path_value) ? AS_CSTRING(path_value) : "/";
    size_t path_size = strlen(path);
    bool path_known = false;
    *is_response = false;

    ObjList *routes = AS_LIST(router->routes);
    for(int i = 0; i + 2 < routes->count; i += 3){
        Value params = router_match(vm,routes->items[i + 1],path,path_size);
        if(IS_NONE(params))
            continue;
        path_known = true;

        const char *route_method = AS_CSTRING(routes->items[i]);
        bool same = strcmp(route_method,"*") == 0 || strcmp(route_method,method) == 0 ||
            (strcmp(route_method,"GET") == 0 && strcmp(method,"HEAD") == 0);
        if(!same)
            continue;

        map_set_name(vm,request,"params",params);
        return routes->items[i + 2];
    }

    if(!IS_NONE(router->fallback))
        return router->fallback;
    *is_response = true;
    if(path_known)
        return http_make_response(vm,405,TEXT_PLAIN,http_cstring(vm,"méthode non autorisée"));
    return http_not_found(vm);
}

static Value router_handle_bound(VM *vm, int argc, Value *args){
    return router_handle(vm,args[-1],argc,args);
}

// Un routeur devient appelable : sa méthode handle, liée à lui.
static Value http_callable(VM *vm, Value handler){
    if(!http_is_router(handler))
        return handler;
    Value native = OBJ_VAL(native_new(vm,"handle",&router_handle_bound));
    return OBJ_VAL(bound_method_new(vm,handler,native));
}

/*
    Les middlewares sont attendus un par un : chacun tourne dans sa fibre, et la
    suite reprend quand sa promesse est réglée. state = [routeur, requête, promesse, indice]
*/
static void dispatch_step(VM *vm, Value state);

static void dispatch_resume(VM *vm, Value state, int index, ObjPromise *source){
    (void)index;
    ObjList *list = AS_LIST(state);
    ObjPromise *target = AS_PROMISE(list->items[2]);
    if(source->state == PROMISE_REJECTED){
        promise_reject(vm,target,source->value);
        return;
    }
    if(!IS_NONE(source->value)){
        promise_resolve(vm,target,source->value);
        return;
    }
    list->items[3] = NUMBER_VAL(AS_NUMBER(list->items[3]) + 1);
    dispatch_step(vm,state);
}

static void dispatch_step(VM *vm, Value state){
    ObjList *list = AS_LIST(state);
    Value self = list->items[0];
    Value request = list->items[1];
    ObjPromise *target = AS_PROMISE(list->items[2]);
    ObjList *middlewares = AS_LIST(router_of(self)->middlewares);

    int index = (int)AS_NUMBER(list->items[3]);
    if(index < middlewares->count){
        Value callable = http_callable(vm,middlewares->items[index]);
        ObjPromise *answer = vm_spawn(vm,callable,1,&request,NULL);
        promise_on_settle(vm,answer,dispatch_resume,state);
        return;
    }

    bool is_response = false;
    Value handler = router_find(vm,self,request,&is_response);
    if(is_response){
        promise_resolve(vm,target,handler);
        return;
    }
    vm_spawn(vm,http_callable(vm,handler),1,&request,target);
}

/**
 * @brief handle(req) : trouve la route de la requête et appelle son gestionnaire.
 *        Sans middleware, le résultat du gestionnaire revient tel quel ; avec, c'est
 *        une promesse.
 */
static Value router_handle(VM *vm, Value self, int argc, Value *args){
    native_check_args(vm,"handle",argc,1);
    Value request = args[0];
    if(!IS_MAP(request))
        vm_error(vm,"`handle` attend une requête (un map), pas %s",value_type_name(request));

    if(AS_LIST(router_of(self)->middlewares)->count == 0){
        bool is_response = false;
        Value handler = router_find(vm,self,request,&is_response);
        if(is_response)
            return handler;
        return vm_call(vm,http_callable(vm,handler),1,&request);
    }

    ObjPromise *target = promise_new(vm);
    ObjList *state = list_new(vm);
    list_append(vm,state,self);
    list_append(vm,state,request);
    list_append(vm,state,OBJ_VAL(target));
    list_append(vm,state,NUMBER_VAL(0));
    vm_push(vm,OBJ_VAL(state));
    dispatch_step(vm,OBJ_VAL(state));
    vm_pop(vm);
    return OBJ_VAL(target);
}


//                          ===================================== $CONNEXIONS ==============================================


typedef enum{
    BODY_NONE,
    BODY_LENGTH,
    BODY_CHUNKED,
    BODY_UNTIL_CLOSE,
}BodyMode;

typedef enum{
    CHUNK_SIZE,
    CHUNK_DATA,
    CHUNK_END,          // le \r\n après les données
    CHUNK_TRAILER,      // les en-têtes de fin, ignorés
}ChunkState;

typedef enum{
    PARSE_NEED,         // il manque des octets
    PARSE_OK,
    PARSE_TOO_LARGE,
    PARSE_INVALID,
}ParseResult;

typedef enum{
    CONN_CONNECT,       // fetch : connexion en cours
    CONN_HANDSHAKE,     // TLS
    CONN_SEND,          // fetch : la requête part
    CONN_HEAD,
    CONN_BODY,
    CONN_HANDLER,       // serveur : le gestionnaire travaille
    CONN_WRITE,         // serveur : la réponse part
    CONN_DONE,
}ConnState;

struct Server;

typedef struct Conn{
    bool is_server;
    ConnState state;
    int fd;
    ObjGeneric *object;
    AsyncWatch *watch;
    #ifdef CEFLO_TLS
        SSL *ssl;
    #endif

    buffer_t in;            // les octets reçus ; ceux d'avant `start` sont lus
    size_t start;
    bool eof;
    buffer_t out;           // les octets à envoyer ; ceux d'avant `sent` sont partis
    size_t sent;

    // Le message en cours de lecture.
    Value message;          // la requête (serveur) ou la réponse (fetch)
    Value headers;
    BodyMode body_mode;
    size_t body_left;
    ChunkState chunk_state;
    buffer_t body;

    // Serveur
    Value server;
    bool idle;
    bool head_only;
    bool keep_alive;
    struct Conn *previous;
    struct Conn *next;

    // fetch
    ObjPromise *promise;
    ast_t *node;            // l'appel de fetch : ses erreurs y sont situées
    Value url;
    char host[256];
    char port[8];
    bool tls;
    bool head_request;
    double timeout;
    int status;
    struct addrinfo *addresses;
    struct addrinfo *address;
    int saved_errno;
}Conn;

typedef struct Server{
    int fd;
    int port;
    bool closed;
    Value handler;
    AsyncWatch *watch;
    Conn *connections;
    ObjGeneric *object;
    #ifdef CEFLO_TLS
        SSL_CTX *tls;
    #endif
}Server;

static void conn_mark(VM *vm, void *pointer){
    Conn *conn = pointer;
    gc_mark_value(vm,conn->message);
    gc_mark_value(vm,conn->headers);
    gc_mark_value(vm,conn->server);
    gc_mark_value(vm,conn->url);
    gc_mark_object(vm,(Obj*)conn->promise);
}

static void conn_close_fd(Conn *conn){
    #ifdef CEFLO_TLS
        if(conn->ssl != NULL){
            SSL_free(conn->ssl);
            conn->ssl = NULL;
        }
    #endif
    if(conn->fd >= 0)
        close(conn->fd);
    conn->fd = -1;
}

// Ferme seulement le descripteur : fetch essaie alors l'adresse suivante avec le même SSL.
static void conn_close_socket(Conn *conn){
    if(conn->fd >= 0)
        close(conn->fd);
    conn->fd = -1;
}

static void conn_destroy(void *pointer){
    Conn *conn = pointer;
    conn_close_fd(conn);
    Buffer_Free(&conn->in);
    Buffer_Free(&conn->out);
    Buffer_Free(&conn->body);
    if(conn->addresses != NULL)
        freeaddrinfo(conn->addresses);
    free(conn);
}

static const NativeClass conn_class = {
    .name = "Connection",
    .mark = conn_mark,
    .destroy = conn_destroy,
};

static Conn *conn_new(VM *vm, bool is_server, int fd){
    Conn *conn = ceflo_alloc(sizeof(*conn));
    memset(conn,0,sizeof(*conn));
    conn->is_server = is_server;
    conn->fd = fd;
    conn->message = NONE_VAL;
    conn->headers = NONE_VAL;
    conn->server = NONE_VAL;
    conn->url = NONE_VAL;
    newBuffer(&conn->in);
    newBuffer(&conn->out);
    newBuffer(&conn->body);
    conn->object = generic_new_class(vm,&conn_class,conn);
    return conn;
}

static void conn_on_io(VM *vm, AsyncWatch *watch, void *data, short revents);

// Attendre `events` sur la connexion, au plus `timeout` ms.
static void conn_wait(Conn *conn, short events, double timeout){
    if(conn->watch == NULL)
        conn->watch = async_watch(conn->fd,events,conn_on_io,conn,NULL,OBJ_VAL(conn->object));
    async_watch_set(conn->watch,events,timeout);
}

static void conn_unwait(Conn *conn){
    async_unwatch(conn->watch);
    conn->watch = NULL;
}

static size_t conn_available(Conn *conn){
    return conn->in.size - conn->start;
}

static const char *conn_data(Conn *conn){
    return conn->in.data + conn->start;
}

/*
    Reçoit tout ce qui est déjà arrivé. Retourne false si la connexion est
    finie (conn->eof) ; `want_write` passe à true si TLS doit d'abord écrire.
*/
static bool conn_receive(Conn *conn, bool *want_write){
    if(conn->start > 0 && (conn->start == conn->in.size || conn->start > 65536)){
        memmove(conn->in.data,conn->in.data + conn->start,conn->in.size - conn->start);
        conn->in.size -= conn->start;
        conn->start = 0;
    }

    char chunk[16384];
    while(!conn->eof){
        #ifdef CEFLO_TLS
        if(conn->ssl != NULL){
            ERR_clear_error();
            int count = SSL_read(conn->ssl,chunk,(int)sizeof(chunk));
            if(count > 0){
                Buffer_Append(&conn->in,chunk,(size_t)count);
                continue;
            }
            int problem = SSL_get_error(conn->ssl,count);
            if(problem == SSL_ERROR_WANT_READ)
                return true;
            if(problem == SSL_ERROR_WANT_WRITE){
                *want_write = true;
                return true;
            }
            ERR_clear_error();
            conn->eof = true;
            return false;
        }
        #endif
        (void)want_write;
        ssize_t count = recv(conn->fd,chunk,sizeof(chunk),0);
        if(count > 0){
            Buffer_Append(&conn->in,chunk,(size_t)count);
            continue;
        }
        if(count < 0 && errno == EINTR)
            continue;
        if(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        conn->eof = true;
    }
    return false;
}

// Envoie ce qui reste dans conn->out. 1 : tout est parti, 0 : il faut attendre, -1 : erreur.
static int conn_flush(Conn *conn, bool *want_read){
    while(conn->sent < conn->out.size){
        size_t left = conn->out.size - conn->sent;
        #ifdef CEFLO_TLS
        if(conn->ssl != NULL){
            ERR_clear_error();
            int count = SSL_write(conn->ssl,conn->out.data + conn->sent,(int)(left > 1048576 ? 1048576 : left));
            if(count > 0){
                conn->sent += (size_t)count;
                continue;
            }
            int problem = SSL_get_error(conn->ssl,count);
            if(problem == SSL_ERROR_WANT_WRITE)
                return 0;
            if(problem == SSL_ERROR_WANT_READ){
                *want_read = true;
                return 0;
            }
            ERR_clear_error();
            return -1;
        }
        #endif
        (void)want_read;
        ssize_t count = send(conn->fd,conn->out.data + conn->sent,left,MSG_NOSIGNAL);
        if(count > 0){
            conn->sent += (size_t)count;
            continue;
        }
        if(count < 0 && errno == EINTR)
            continue;
        if(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }
    conn->out.size = 0;
    conn->sent = 0;
    return 1;
}

// Une réponse courte, envoyée au mieux avant de fermer : 400, 413, 431.
static void conn_send_simple(Conn *conn, int status, const char *text){
    char head[256];
    int size = snprintf(head,sizeof(head),"HTTP/1.1 %d %s\r\nContent-Type: " TEXT_PLAIN "\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",status,http_reason(status),strlen(text),text);
    conn->out.size = 0;
    conn->sent = 0;
    Buffer_Append(&conn->out,head,(size_t)size);
    bool ignored = false;
    conn_flush(conn,&ignored);
}


//                          ===================================== $LECTURE ==============================================


// Une ligne de conn->in à partir de `from` : sa longueur sans \r\n, et où commence la suivante. false s'il manque la fin.
static bool find_line(Conn *conn, size_t from, size_t *length, size_t *next){
    const char *start = conn->in.data + from;
    const char *newline = memchr(start,'\n',conn->in.size - from);
    if(newline == NULL)
        return false;
    size_t size = (size_t)(newline - start);
    *next = from + size + 1;
    if(size > 0 && start[size - 1] == '\r')
        size -= 1;
    *length = size;
    return true;
}

static void parse_header_line(VM *vm, Value headers, const char *line, size_t length){
    const char *colon = memchr(line,':',length);
    if(colon == NULL)
        return;

    size_t name_size = (size_t)(colon - line);
    char *name = ceflo_alloc(name_size + 1);
    for(size_t i = 0; i < name_size; i++)
        name[i] = (char)tolower((unsigned char)line[i]);
    name[name_size] = '\0';

    const char *value = colon + 1;
    const char *end = line + length;
    while(value < end && (*value == ' ' || *value == '\t'))
        value += 1;
    while(end > value && (end[-1] == ' ' || end[-1] == '\t'))
        end -= 1;

    Value key = http_text(vm,name,name_size);
    Value existing = map_get_name(vm,headers,name);
    free(name);
    Value text = http_text(vm,value,(size_t)(end - value));
    if(IS_STRING(existing)){
        buffer_t joined;
        newBuffer(&joined);
        Buffer_Append(&joined,AS_CSTRING(existing),(size_t)AS_STRING(existing)->length);
        Buffer_Append_Str(&joined,", ");
        Buffer_Append(&joined,AS_CSTRING(text),(size_t)AS_STRING(text)->length);
        text = http_text(vm,joined.data,joined.size);
        Buffer_Free(&joined);
    }
    map_set(vm,AS_MAP(headers),key,text);
}

/*
    La tête d'un message : la première ligne et les en-têtes jusqu'à la ligne vide.
    Les lignes vides avant la première sont ignorées. En cas de succès, la première
    ligne est dans [*line, *line + *length) et les en-têtes dans conn->headers.
*/
static ParseResult parse_head(VM *vm, Conn *conn, size_t *line_start, size_t *line_length){
    size_t from = conn->start;
    size_t length, next;
    while(find_line(conn,from,&length,&next) && length == 0){
        from = next;
        conn->start = next;
    }

    if(!find_line(conn,from,&length,&next))
        return conn_available(conn) > HTTP_HEAD_MAX ? PARSE_TOO_LARGE : PARSE_NEED;
    if(length > HTTP_HEAD_MAX)
        return PARSE_TOO_LARGE;
    *line_start = from;
    *line_length = length;

    // Les en-têtes ne sont lus qu'une fois la ligne vide arrivée.
    size_t headers_start = next;
    size_t cursor = next;
    size_t total = 0;
    while(true){
        if(!find_line(conn,cursor,&length,&next))
            return conn->in.size - headers_start > HTTP_HEAD_MAX ? PARSE_TOO_LARGE : PARSE_NEED;
        cursor = next;
        if(length == 0)
            break;
        total += length;
        if(total > HTTP_HEAD_MAX)
            return PARSE_TOO_LARGE;
    }

    conn->headers = OBJ_VAL(map_new(vm));
    cursor = headers_start;
    while(true){
        find_line(conn,cursor,&length,&next);
        if(length == 0)
            break;
        parse_header_line(vm,conn->headers,conn->in.data + cursor,length);
        cursor = next;
    }
    conn->start = next;
    return PARSE_OK;
}

// Choisit comment lire le corps, d'après les en-têtes.
static ParseResult body_begin(VM *vm, Conn *conn, bool until_close){
    conn->body.size = 0;
    conn->chunk_state = CHUNK_SIZE;
    if(http_header_has(vm,conn->headers,"transfer-encoding","chunked")){
        conn->body_mode = BODY_CHUNKED;
        return PARSE_OK;
    }

    const char *length_text = http_header(vm,conn->headers,"content-length");
    if(length_text != NULL){
        char *end = NULL;
        double size = strtod(length_text,&end);
        if(end == length_text || size < 0 || size != floor(size))
            return PARSE_INVALID;
        if(size > HTTP_BODY_MAX)
            return PARSE_TOO_LARGE;
        conn->body_mode = BODY_LENGTH;
        conn->body_left = (size_t)size;
        return PARSE_OK;
    }

    conn->body_mode = until_close ? BODY_UNTIL_CLOSE : BODY_NONE;
    return PARSE_OK;
}

// Avance dans le corps avec les octets arrivés.
static ParseResult body_step(Conn *conn){
    switch(conn->body_mode){
        case BODY_NONE:
            return PARSE_OK;

        case BODY_LENGTH:{
            size_t take = conn_available(conn) < conn->body_left ? conn_available(conn) : conn->body_left;
            Buffer_Append(&conn->body,conn_data(conn),take);
            conn->start += take;
            conn->body_left -= take;
            return conn->body_left == 0 ? PARSE_OK : PARSE_NEED;
        }

        case BODY_UNTIL_CLOSE:{
            if(conn->body.size + conn_available(conn) > HTTP_BODY_MAX)
                return PARSE_TOO_LARGE;
            Buffer_Append(&conn->body,conn_data(conn),conn_available(conn));
            conn->start = conn->in.size;
            return conn->eof ? PARSE_OK : PARSE_NEED;
        }

        case BODY_CHUNKED:
            break;
    }

    // Un corps en morceaux : "5\r\nhello\r\n0\r\n\r\n"
    while(true){
        size_t length, next;
        switch(conn->chunk_state){
            case CHUNK_SIZE:{
                if(!find_line(conn,conn->start,&length,&next))
                    return conn_available(conn) > 1024 ? PARSE_INVALID : PARSE_NEED;
                const char *line = conn_data(conn);
                size_t size = 0;
                size_t i = 0;
                for(; i < length && http_hex_digit(line[i]) >= 0; i++){
                    size = size * 16 + (size_t)http_hex_digit(line[i]);
                    if(size > HTTP_BODY_MAX)
                        return PARSE_TOO_LARGE;
                }
                if(i == 0)
                    return PARSE_INVALID;
                conn->start = next;
                if(size == 0){
                    conn->chunk_state = CHUNK_TRAILER;
                }else{
                    if(conn->body.size + size > HTTP_BODY_MAX)
                        return PARSE_TOO_LARGE;
                    conn->body_left = size;
                    conn->chunk_state = CHUNK_DATA;
                }
                break;
            }
            case CHUNK_DATA:{
                size_t take = conn_available(conn) < conn->body_left ? conn_available(conn) : conn->body_left;
                Buffer_Append(&conn->body,conn_data(conn),take);
                conn->start += take;
                conn->body_left -= take;
                if(conn->body_left > 0)
                    return PARSE_NEED;
                conn->chunk_state = CHUNK_END;
                break;
            }
            case CHUNK_END:
                if(!find_line(conn,conn->start,&length,&next))
                    return conn_available(conn) > 16 ? PARSE_INVALID : PARSE_NEED;
                conn->start = next;
                conn->chunk_state = CHUNK_SIZE;
                break;
            case CHUNK_TRAILER:
                if(!find_line(conn,conn->start,&length,&next))
                    return conn_available(conn) > HTTP_HEAD_MAX ? PARSE_TOO_LARGE : PARSE_NEED;
                conn->start = next;
                if(length == 0)
                    return PARSE_OK;
                break;
        }
    }
}


//                          ===================================== $SERVEUR ==============================================


static void server_close(Server *server){
    if(server->closed)
        return;
    server->closed = true;
    async_unwatch(server->watch);
    server->watch = NULL;
    close(server->fd);
    server->fd = -1;

    // Les connexions qui attendent une nouvelle requête se terminent tout de suite.
    for(Conn *conn = server->connections; conn != NULL; conn = conn->next){
        if(conn->idle)
            shutdown(conn->fd,SHUT_RDWR);
    }
}

static void server_mark(VM *vm, void *pointer){
    gc_mark_value(vm,((Server*)pointer)->handler);
}

static void server_destroy(void *pointer){
    Server *server = pointer;
    if(!server->closed && server->fd >= 0)
        close(server->fd);
    #ifdef CEFLO_TLS
        if(server->tls != NULL)
            SSL_CTX_free(server->tls);
    #endif
    // Les connexions encore ouvertes gardent le serveur en vie : il n'en reste plus ici.
    free(server);
}

static bool server_get(VM *vm, Value self, ObjString *name, Value *result){
    (void)vm;
    Server *server = AS_GENERIC(self)->pointer;
    if(name->length == 4 && memcmp(name->chars,"port",4) == 0){
        *result = NUMBER_VAL(server->port);
        return true;
    }
    if(name->length == 6 && memcmp(name->chars,"closed",6) == 0){
        *result = BOOL_VAL(server->closed);
        return true;
    }
    return false;
}

static Value server_method_close(VM *vm, Value self, int argc, Value *args){
    (void)args;
    native_check_args(vm,"close",argc,0);
    server_close(AS_GENERIC(self)->pointer);
    return NONE_VAL;
}

static void server_to_buffer(VM *vm, buffer_t *buffer, Value self){
    (void)vm;
    Server *server = AS_GENERIC(self)->pointer;
    char text[64];
    snprintf(text,sizeof(text),"<Server %d%s>",server->port,server->closed ? " fermé" : "");
    Buffer_Append_Str(buffer,text);
}

static const NativeClassMethod server_methods[] = {
    {"close",&server_method_close},
    {NULL,NULL},
};

static const NativeClass server_class = {
    .name = "Server",
    .methods = server_methods,
    .get = server_get,
    .mark = server_mark,
    .destroy = server_destroy,
    .to_buffer = server_to_buffer,
};

static Server *conn_server(Conn *conn){
    return AS_GENERIC(conn->server)->pointer;
}

static void conn_finish(Conn *conn){
    if(conn->state == CONN_DONE)
        return;
    conn->state = CONN_DONE;
    conn_unwait(conn);
    #ifdef CEFLO_TLS
        if(conn->ssl != NULL)
            SSL_shutdown(conn->ssl);
    #endif
    conn_close_fd(conn);

    if(conn->is_server){
        Server *server = conn_server(conn);
        if(conn->previous != NULL)
            conn->previous->next = conn->next;
        else
            server->connections = conn->next;
        if(conn->next != NULL)
            conn->next->previous = conn->previous;
        conn->previous = conn->next = NULL;
    }
    conn->message = NONE_VAL;
    conn->headers = NONE_VAL;
    Buffer_Free(&conn->in);
    Buffer_Free(&conn->out);
    Buffer_Free(&conn->body);
}

static void server_read(VM *vm, Conn *conn);

// Une requête complète : le gestionnaire part dans sa fibre.
static void server_on_handler_done(VM *vm, Value state, int index, ObjPromise *source);

static void server_dispatch(VM *vm, Conn *conn){
    Value request = conn->message;
    Value body = http_text(vm,conn->body.data,conn->body.size);
    map_set_name(vm,request,"body",body);
    map_set_name(vm,request,"json",http_json_method(vm,body));
    conn->body.size = 0;

    Value version = map_get_name(vm,request,"version");
    bool http10 = IS_STRING(version) && strcmp(AS_CSTRING(version),"HTTP/1.0") == 0;
    conn->keep_alive = http10 ? http_header_has(vm,conn->headers,"connection","keep-alive") :
        !http_header_has(vm,conn->headers,"connection","close");
    conn->head_only = strcmp(AS_CSTRING(map_get_name(vm,request,"method")),"HEAD") == 0;

    conn->state = CONN_HANDLER;
    conn_unwait(conn);

    Value self = OBJ_VAL(conn->object);
    vm_push(vm,self);
    Value handler = http_callable(vm,conn_server(conn)->handler);
    vm_push(vm,handler);
    ObjPromise *result = vm_spawn(vm,handler,1,&request,NULL);
    promise_on_settle(vm,result,server_on_handler_done,self);
    vm_pop(vm);
    vm_pop(vm);
}

static void server_print_error(VM *vm, Value error){
    Value message = IS_MAP(error) ? map_get_name(vm,error,"message") : UNDEFINED_VAL;
    buffer_t text;
    newBuffer(&text);
    vm_value_to_buffer(vm,&text,IS_UNDEFINED(message) ? error : message);
    fflush(stdout);
    fprintf(stderr,"http: erreur dans le gestionnaire : %.*s\n",(int)text.size,text.data != NULL ? text.data : "");
    Buffer_Free(&text);
}

static Value server_error_response(VM *vm){
    return http_make_response(vm,500,TEXT_PLAIN,http_cstring(vm,"erreur interne du serveur"));
}

static void server_write(VM *vm, Conn *conn){
    bool want_read = false;
    int sent = conn_flush(conn,&want_read);
    if(sent < 0){
        conn_finish(conn);
        return;
    }
    if(sent == 0){
        conn_wait(conn,want_read ? POLLIN : POLLOUT,HTTP_READ_TIMEOUT);
        return;
    }
    if(!conn->keep_alive){
        conn_finish(conn);
        return;
    }
    // La requête suivante : peut-être déjà là.
    conn->message = NONE_VAL;
    conn->headers = NONE_VAL;
    conn->state = CONN_HEAD;
    server_read(vm,conn);
}

static void server_on_handler_done(VM *vm, Value state, int index, ObjPromise *source){
    (void)index;
    Conn *conn = AS_GENERIC(state)->pointer;
    if(conn->state != CONN_HANDLER)
        return;

    Value result = source->value;
    if(source->state == PROMISE_REJECTED){
        server_print_error(vm,result);
        result = server_error_response(vm);
    }
    conn->keep_alive = conn->keep_alive && !conn_server(conn)->closed;

    Value args[3] = {result,BOOL_VAL(conn->head_only),BOOL_VAL(conn->keep_alive)};
    Value serialize = OBJ_VAL(native_new(vm,"serialize",&http_serialize));
    vm_push(vm,serialize);
    vm_push(vm,result);
    Value text;
    if(!vm_try_call(vm,serialize,3,args,&text)){
        server_print_error(vm,text);
        args[0] = server_error_response(vm);
        vm_try_call(vm,serialize,3,args,&text);
    }
    vm_pop(vm);
    vm_pop(vm);

    if(conn->state == CONN_DONE || !IS_STRING(text))
        return;
    conn->out.size = 0;
    conn->sent = 0;
    Buffer_Append(&conn->out,AS_CSTRING(text),(size_t)AS_STRING(text)->length);
    conn->state = CONN_WRITE;
    server_write(vm,conn);
}

// La première ligne d'une requête : "GET /a?b=1 HTTP/1.1". false si elle est invalide.
static bool server_build_request(VM *vm, Conn *conn, const char *line, size_t length){
    const char *space = memchr(line,' ',length);
    const char *second = space != NULL ? memchr(space + 1,' ',length - (size_t)(space + 1 - line)) : NULL;
    if(space == NULL || second == NULL || space == line)
        return false;

    Value request = OBJ_VAL(map_new(vm));
    conn->message = request;
    map_set_name(vm,request,"method",http_text(vm,line,(size_t)(space - line)));

    const char *target = space + 1;
    size_t target_size = (size_t)(second - target);
    map_set_name(vm,request,"url",http_text(vm,target,target_size));
    map_set_name(vm,request,"version",http_text(vm,second + 1,length - (size_t)(second + 1 - line)));

    const char *question = memchr(target,'?',target_size);
    size_t path_size = question != NULL ? (size_t)(question - target) : target_size;
    map_set_name(vm,request,"path",http_decode(vm,target,path_size,false));
    map_set_name(vm,request,"query",question != NULL ?
        http_parse_query(vm,question + 1,target_size - path_size - 1) : OBJ_VAL(map_new(vm)));
    map_set_name(vm,request,"params",OBJ_VAL(map_new(vm)));
    map_set_name(vm,request,"headers",conn->headers);
    return true;
}

// Lit ce qui est arrivé et avance : tête, puis corps, puis le gestionnaire.
static void server_read(VM *vm, Conn *conn){
    bool want_write = false;
    conn_receive(conn,&want_write);

    if(conn->state == CONN_HEAD){
        Server *server = conn_server(conn);
        if(server->closed && conn_available(conn) == 0){
            conn_finish(conn);
            return;
        }

        size_t line_start = 0, line_length = 0;
        conn->idle = conn_available(conn) == 0;
        ParseResult head = parse_head(vm,conn,&line_start,&line_length);
        if(head == PARSE_TOO_LARGE){
            conn_send_simple(conn,431,"en-têtes trop longs");
            conn_finish(conn);
            return;
        }
        if(head == PARSE_NEED){
            if(conn->eof){
                conn_finish(conn);
                return;
            }
            conn->idle = conn_available(conn) == 0;
            conn_wait(conn,want_write ? POLLOUT : POLLIN,conn->idle ? HTTP_IDLE_TIMEOUT : HTTP_READ_TIMEOUT);
            return;
        }
        conn->idle = false;

        // conn->in peut bouger : la ligne est copiée avant de construire la requête.
        char *line = ceflo_alloc(line_length + 1);
        memcpy(line,conn->in.data + line_start,line_length);
        bool valid = server_build_request(vm,conn,line,line_length);
        free(line);
        if(!valid){
            conn_send_simple(conn,400,"requête invalide");
            conn_finish(conn);
            return;
        }

        if(http_header_has(vm,conn->headers,"expect","100-continue")){
            Buffer_Append_Str(&conn->out,"HTTP/1.1 100 Continue\r\n\r\n");
            bool ignored = false;
            conn_flush(conn,&ignored);
        }

        ParseResult begin = body_begin(vm,conn,false);
        if(begin != PARSE_OK){
            conn_send_simple(conn,begin == PARSE_TOO_LARGE ? 413 : 400,begin == PARSE_TOO_LARGE ? "corps trop long" : "corps invalide");
            conn_finish(conn);
            return;
        }
        conn->state = CONN_BODY;
    }

    if(conn->state == CONN_BODY){
        ParseResult body = body_step(conn);
        if(body == PARSE_NEED){
            if(conn->eof){
                conn_finish(conn);
                return;
            }
            conn_wait(conn,want_write ? POLLOUT : POLLIN,HTTP_READ_TIMEOUT);
            return;
        }
        if(body != PARSE_OK){
            conn_send_simple(conn,body == PARSE_TOO_LARGE ? 413 : 400,body == PARSE_TOO_LARGE ? "corps trop long" : "corps invalide");
            conn_finish(conn);
            return;
        }
        server_dispatch(vm,conn);
    }
}


//                          ===================================== $TLS ==============================================


#ifdef CEFLO_TLS

static SSL_CTX *tls_client_context;
static char tls_client_ca[1024];

/*
    OpenSSL écrit sur le socket avec write() : sous Linux, un client parti donnerait
    SIGPIPE et tuerait le programme. Le signal est ignoré dès qu'une connexion TLS
    existe (macOS a déjà SO_NOSIGPIPE sur chaque socket).
*/
static void tls_ignore_sigpipe(void){
    static bool done = false;
    if(!done){
        signal(SIGPIPE,SIG_IGN);
        done = true;
    }
}

// La dernière erreur d'OpenSSL, et la file d'erreurs vidée pour la suivante.
static const char *tls_error_text(void){
    static char text[256];
    unsigned long code = ERR_peek_last_error();
    ERR_clear_error();
    if(code == 0)
        return "erreur TLS";
    ERR_error_string_n(code,text,sizeof(text));
    return text;
}

// Un fichier de certificat ou de clé qu'OpenSSL ne pourra pas ouvrir : son erreur, plus claire.
static const char *tls_file_problem(const char *path){
    static char text[1200];
    if(access(path,R_OK) == 0)
        return NULL;
    snprintf(text,sizeof(text),"`%s` : %s",path,strerror(errno));
    return text;
}

// Le contexte des clients : les certificats du système, ou ceux du fichier `ca`.
static SSL_CTX *tls_client(const char *ca, const char **problem){
    if(tls_client_context != NULL && strcmp(tls_client_ca,ca != NULL ? ca : "") == 0)
        return tls_client_context;
    if(tls_client_context != NULL)
        SSL_CTX_free(tls_client_context);
    tls_client_context = NULL;
    if(ca != NULL && (*problem = tls_file_problem(ca)) != NULL)
        return NULL;
    ERR_clear_error();

    SSL_CTX *context = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_min_proto_version(context,TLS1_2_VERSION);
    SSL_CTX_set_verify(context,SSL_VERIFY_PEER,NULL);
    bool loaded = ca != NULL ? SSL_CTX_load_verify_locations(context,ca,NULL) == 1 :
        SSL_CTX_set_default_verify_paths(context) == 1;
    if(!loaded){
        *problem = tls_error_text();
        SSL_CTX_free(context);
        tls_client_context = NULL;
        return NULL;
    }
    snprintf(tls_client_ca,sizeof(tls_client_ca),"%s",ca != NULL ? ca : "");
    tls_client_context = context;
    return context;
}

/*
    La poignée de main : 1 finie, 0 il faut attendre (want_write dit quoi), -1 échec.
*/
static int tls_handshake(Conn *conn, bool *want_write){
    ERR_clear_error();     // une erreur d'une autre connexion ne doit pas passer pour la sienne
    int done = conn->is_server ? SSL_accept(conn->ssl) : SSL_connect(conn->ssl);
    if(done == 1)
        return 1;
    int problem = SSL_get_error(conn->ssl,done);
    if(problem == SSL_ERROR_WANT_READ){
        *want_write = false;
        return 0;
    }
    if(problem == SSL_ERROR_WANT_WRITE){
        *want_write = true;
        return 0;
    }
    return -1;
}

#endif

#ifdef CEFLO_TLS
    #define HTTP_HAS_TLS true
#else
    #define HTTP_HAS_TLS false
#endif


//                          ===================================== $ACCEPTER ==============================================


static void server_on_accept(VM *vm, AsyncWatch *watch, void *data, short revents){
    (void)watch;(void)revents;
    Server *server = data;

    while(!server->closed){
        int fd = accept(server->fd,NULL,NULL);
        if(fd < 0)
            return;
        http_set_nonblocking(fd);
        int yes = 1;
        setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes));

        Conn *conn = conn_new(vm,true,fd);
        conn->server = OBJ_VAL(server->object);
        conn->next = server->connections;
        if(server->connections != NULL)
            server->connections->previous = conn;
        server->connections = conn;

        #ifdef CEFLO_TLS
        if(server->tls != NULL){
            conn->ssl = SSL_new(server->tls);
            SSL_set_fd(conn->ssl,fd);
            conn->state = CONN_HANDSHAKE;
            conn_wait(conn,POLLIN,HTTP_READ_TIMEOUT);
            continue;
        }
        #endif
        conn->state = CONN_HEAD;
        conn->idle = true;
        conn_wait(conn,POLLIN,HTTP_IDLE_TIMEOUT);
    }
}

#ifdef CEFLO_TLS
// serve({ port, tls: { cert, key } }) : le contexte TLS du serveur.
static SSL_CTX *server_tls(VM *vm, Value options){
    Value tls = map_get_name(vm,options,"tls");
    if(IS_UNDEFINED(tls) || IS_NONE(tls))
        return NULL;
    if(!IS_MAP(tls))
        vm_error(vm,"`serve` : tls attend { cert, key }, pas %s",value_type_name(tls));
    Value cert = map_get_name(vm,tls,"cert");
    Value key = map_get_name(vm,tls,"key");
    if(!IS_STRING(cert) || !IS_STRING(key))
        vm_error(vm,"`serve` : tls attend { cert, key }, les chemins du certificat et de sa clé");

    const char *missing = tls_file_problem(AS_CSTRING(cert));
    if(missing == NULL)
        missing = tls_file_problem(AS_CSTRING(key));
    if(missing != NULL)
        vm_error(vm,"`serve` : certificat ou clé illisible (%s)",missing);

    tls_ignore_sigpipe();
    ERR_clear_error();
    SSL_CTX *context = SSL_CTX_new(TLS_server_method());
    SSL_CTX_set_min_proto_version(context,TLS1_2_VERSION);
    if(SSL_CTX_use_certificate_chain_file(context,AS_CSTRING(cert)) != 1 ||
       SSL_CTX_use_PrivateKey_file(context,AS_CSTRING(key),SSL_FILETYPE_PEM) != 1 ||
       SSL_CTX_check_private_key(context) != 1){
        const char *problem = tls_error_text();
        SSL_CTX_free(context);
        vm_error(vm,"`serve` : certificat ou clé illisible (%s)",problem);
    }
    return context;
}
#endif

/**
 * @brief serve(8080, gestionnaire) ou serve({ port: 8080, host: "127.0.0.1" }, gestionnaire)
 *        Le serveur écoute tout de suite et le programme reste en vie tant qu'il est ouvert.
 *        Le port 0 en choisit un libre : serveur.port le donne.
 */
static Value http_serve(VM *vm, int argc, Value *args){
    native_check_args(vm,"serve",argc,2);

    double port = 0;
    const char *host = "0.0.0.0";
    if(IS_NUMBER(args[0])){
        port = AS_NUMBER(args[0]);
    }else if(IS_MAP(args[0])){
        Value port_value = map_get_name(vm,args[0],"port");
        Value host_value = map_get_name(vm,args[0],"host");
        if(IS_NUMBER(port_value))
            port = AS_NUMBER(port_value);
        if(IS_STRING(host_value))
            host = AS_CSTRING(host_value);
        #ifndef CEFLO_TLS
            Value tls = map_get_name(vm,args[0],"tls");
            if(!IS_UNDEFINED(tls) && !IS_NONE(tls))
                vm_error(vm,"`serve` : https n'est pas pris en charge (CeFlo compilé sans TLS)");
        #endif
    }else{
        vm_error(vm,"`serve` attend un port ou { port, host }, pas %s",value_type_name(args[0]));
    }
    if(port < 0 || port > 65535 || port != floor(port))
        vm_error(vm,"`serve` : le port %g n'existe pas",port);
    if(!http_is_callable(args[1]))
        vm_error(vm,"`serve` attend une fonction ou un routeur, pas %s",value_type_name(args[1]));

    #ifdef CEFLO_TLS
        SSL_CTX *tls = IS_MAP(args[0]) ? server_tls(vm,args[0]) : NULL;
    #endif

    char port_text[16];
    snprintf(port_text,sizeof(port_text),"%d",(int)port);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE};
    struct addrinfo *address = NULL;
    int problem = getaddrinfo(host,port_text,&hints,&address);
    if(problem != 0){
        #ifdef CEFLO_TLS
            if(tls != NULL) SSL_CTX_free(tls);
        #endif
        vm_error(vm,"`serve` : adresse `%s` inconnue (%s)",host,gai_strerror(problem));
    }

    int fd = socket(address->ai_family,address->ai_socktype | SOCK_CLOEXEC,address->ai_protocol);
    int yes = 1;
    if(fd >= 0)
        setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes));
    if(fd < 0 || bind(fd,address->ai_addr,address->ai_addrlen) != 0 || listen(fd,512) != 0){
        int saved = errno;
        if(fd >= 0)
            close(fd);
        freeaddrinfo(address);
        #ifdef CEFLO_TLS
            if(tls != NULL) SSL_CTX_free(tls);
        #endif
        vm_error(vm,"`serve` : impossible d'écouter sur le port %d : %s",(int)port,strerror(saved));
    }
    freeaddrinfo(address);
    http_set_nonblocking(fd);

    struct sockaddr_storage bound;
    socklen_t bound_size = sizeof(bound);
    getsockname(fd,(struct sockaddr*)&bound,&bound_size);
    int real_port = bound.ss_family == AF_INET6 ?
        ntohs(((struct sockaddr_in6*)&bound)->sin6_port) : ntohs(((struct sockaddr_in*)&bound)->sin_port);

    Server *server = ceflo_alloc(sizeof(*server));
    memset(server,0,sizeof(*server));
    server->fd = fd;
    server->port = real_port;
    server->handler = args[1];
    #ifdef CEFLO_TLS
        server->tls = tls;
    #endif
    server->object = generic_new_class(vm,&server_class,server);
    // La surveillance garde le serveur en vie, même si le script ne le garde nulle part.
    server->watch = async_watch(fd,POLLIN,server_on_accept,server,NULL,OBJ_VAL(server->object));
    return OBJ_VAL(server->object);
}


//                          ===================================== $CLIENT ==============================================


static void fetch_fail(VM *vm, Conn *conn, const char *format, ...) __attribute__((format(printf,3,4)));

static void fetch_fail(VM *vm, Conn *conn, const char *format, ...){
    char text[1024];
    va_list args;
    va_start(args,format);
    vsnprintf(text,sizeof(text),format,args);
    va_end(args);

    ObjPromise *promise = conn->promise;
    conn_finish(conn);
    promise_reject(vm,promise,vm_error_value(vm,conn->node,"%s",text));
}

static void fetch_connect_next(VM *vm, Conn *conn);

// La connexion est établie : TLS, puis la requête part.
static void fetch_connected(VM *vm, Conn *conn){
    (void)vm;
    int yes = 1;
    setsockopt(conn->fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes));
    conn->state = CONN_SEND;
    #ifdef CEFLO_TLS
    if(conn->ssl != NULL){
        SSL_set_fd(conn->ssl,conn->fd);
        conn->state = CONN_HANDSHAKE;
    }
    #endif
    conn_wait(conn,POLLOUT,conn->timeout);
}

// Essaie l'adresse suivante. Toutes ont échoué : la promesse est rejetée.
static void fetch_connect_next(VM *vm, Conn *conn){
    while(conn->address != NULL){
        struct addrinfo *address = conn->address;
        conn->address = address->ai_next;

        int fd = socket(address->ai_family,address->ai_socktype | SOCK_CLOEXEC,address->ai_protocol);
        if(fd < 0){
            conn->saved_errno = errno;
            continue;
        }
        http_set_nonblocking(fd);
        conn->fd = fd;

        if(connect(fd,address->ai_addr,address->ai_addrlen) == 0){
            fetch_connected(vm,conn);
            return;
        }
        if(errno == EINPROGRESS){
            conn->state = CONN_CONNECT;
            conn_wait(conn,POLLOUT,conn->timeout);
            return;
        }
        conn->saved_errno = errno;
        conn_unwait(conn);
        conn_close_socket(conn);
    }

    fetch_fail(vm,conn,"`fetch` : connexion impossible à %s:%s (%s)",conn->host,conn->port,strerror(conn->saved_errno));
}

// La réponse est entière : { status, ok, statusText, headers, body, url, json() }
static void fetch_done(VM *vm, Conn *conn){
    Value response = OBJ_VAL(map_new(vm));
    conn->message = response;
    map_set_name(vm,response,"status",NUMBER_VAL(conn->status));
    map_set_name(vm,response,"ok",BOOL_VAL(conn->status >= 200 && conn->status < 300));
    map_set_name(vm,response,"statusText",http_cstring(vm,http_reason(conn->status)));
    map_set_name(vm,response,"headers",conn->headers);
    Value body = http_text(vm,conn->body.data,conn->body.size);
    map_set_name(vm,response,"body",body);
    map_set_name(vm,response,"url",conn->url);
    map_set_name(vm,response,"json",http_json_method(vm,body));

    ObjPromise *promise = conn->promise;
    conn_finish(conn);
    promise_resolve(vm,promise,response);
}

// Lit la réponse : les têtes 1xx sont sautées, puis la vraie tête, puis le corps.
static void fetch_read(VM *vm, Conn *conn){
    bool want_write = false;
    conn_receive(conn,&want_write);

    while(conn->state == CONN_HEAD){
        size_t line_start = 0, line_length = 0;
        ParseResult head = parse_head(vm,conn,&line_start,&line_length);
        if(head == PARSE_NEED){
            if(!conn->eof){
                conn_wait(conn,want_write ? POLLOUT : POLLIN,conn->timeout);
                return;
            }
            bool has_line = memchr(conn_data(conn),'\n',conn_available(conn)) != NULL;
            if(has_line)
                fetch_fail(vm,conn,"`fetch` : réponse incomplète de %s",conn->host);
            else
                fetch_fail(vm,conn,"`fetch` : pas de réponse de %s",conn->host);
            return;
        }
        if(head == PARSE_TOO_LARGE){
            fetch_fail(vm,conn,"`fetch` : réponse incomplète de %s",conn->host);
            return;
        }

        const char *line = conn->in.data + line_start;
        const char *space = memchr(line,' ',line_length);
        if(line_length < 12 || strncmp(line,"HTTP/",5) != 0 || space == NULL){
            fetch_fail(vm,conn,"`fetch` : réponse invalide de %s",conn->host);
            return;
        }
        conn->status = atoi(space + 1);
        if(conn->status >= 100 && conn->status < 200)
            continue;

        if(conn->head_request || conn->status == 204 || conn->status == 304){
            conn->body_mode = BODY_NONE;
        }else{
            ParseResult begin = body_begin(vm,conn,true);
            if(begin == PARSE_TOO_LARGE){
                fetch_fail(vm,conn,"`fetch` : la réponse de %s est trop longue",conn->host);
                return;
            }
            if(begin != PARSE_OK){
                fetch_fail(vm,conn,"`fetch` : réponse incomplète de %s",conn->host);
                return;
            }
        }
        conn->state = CONN_BODY;
    }

    ParseResult body = body_step(conn);
    if(body == PARSE_NEED){
        if(!conn->eof){
            conn_wait(conn,want_write ? POLLOUT : POLLIN,conn->timeout);
            return;
        }
        fetch_fail(vm,conn,"`fetch` : réponse incomplète de %s",conn->host);
        return;
    }
    if(body == PARSE_TOO_LARGE){
        fetch_fail(vm,conn,"`fetch` : la réponse de %s est trop longue",conn->host);
        return;
    }
    if(body != PARSE_OK){
        fetch_fail(vm,conn,"`fetch` : réponse incomplète de %s",conn->host);
        return;
    }
    fetch_done(vm,conn);
}

static void fetch_send(VM *vm, Conn *conn){
    bool want_read = false;
    int sent = conn_flush(conn,&want_read);
    if(sent < 0){
        fetch_fail(vm,conn,"`fetch` : l'envoi de la requête à %s a échoué",conn->host);
        return;
    }
    if(sent == 0){
        conn_wait(conn,want_read ? POLLIN : POLLOUT,conn->timeout);
        return;
    }
    conn->state = CONN_HEAD;
    fetch_read(vm,conn);
}

// Le descripteur d'une connexion est prêt (ou le délai est passé : revents 0).
static void conn_on_io(VM *vm, AsyncWatch *watch, void *data, short revents){
    (void)watch;
    Conn *conn = data;
    bool timed_out = revents == 0;

    if(conn->is_server){
        if(timed_out){
            conn_finish(conn);
            return;
        }
        switch(conn->state){
            #ifdef CEFLO_TLS
            case CONN_HANDSHAKE:{
                bool want_write = false;
                int done = tls_handshake(conn,&want_write);
                if(done < 0){
                    ERR_clear_error();
                    conn_finish(conn);
                }else if(done == 0){
                    conn_wait(conn,want_write ? POLLOUT : POLLIN,HTTP_READ_TIMEOUT);
                }else{
                    conn->state = CONN_HEAD;
                    conn->idle = true;
                    server_read(vm,conn);
                }
                return;
            }
            #endif
            case CONN_HEAD:
            case CONN_BODY:
                server_read(vm,conn);
                return;
            case CONN_WRITE:
                server_write(vm,conn);
                return;
            default:
                return;
        }
    }

    switch(conn->state){
        case CONN_CONNECT:{
            int failure = 0;
            socklen_t size = sizeof(failure);
            if(timed_out)
                failure = ETIMEDOUT;
            else
                getsockopt(conn->fd,SOL_SOCKET,SO_ERROR,&failure,&size);
            if(failure != 0){
                conn->saved_errno = failure;
                conn_unwait(conn);
                conn_close_socket(conn);
                fetch_connect_next(vm,conn);
                return;
            }
            fetch_connected(vm,conn);
            return;
        }
        #ifdef CEFLO_TLS
        case CONN_HANDSHAKE:{
            if(timed_out){
                fetch_fail(vm,conn,"`fetch` : pas de réponse de %s",conn->host);
                return;
            }
            bool want_write = false;
            int done = tls_handshake(conn,&want_write);
            if(done < 0){
                long verify = SSL_get_verify_result(conn->ssl);
                if(verify != X509_V_OK)
                    fetch_fail(vm,conn,"`fetch` : certificat refusé pour %s (%s)",conn->host,X509_verify_cert_error_string(verify));
                else
                    fetch_fail(vm,conn,"`fetch` : connexion TLS impossible à %s (%s)",conn->host,tls_error_text());
            }else if(done == 0){
                conn_wait(conn,want_write ? POLLOUT : POLLIN,conn->timeout);
            }else{
                conn->state = CONN_SEND;
                fetch_send(vm,conn);
            }
            return;
        }
        #endif
        case CONN_SEND:
            if(timed_out){
                fetch_fail(vm,conn,"`fetch` : l'envoi de la requête à %s a échoué",conn->host);
                return;
            }
            fetch_send(vm,conn);
            return;
        case CONN_HEAD:
        case CONN_BODY:
            if(timed_out){
                if(conn->state == CONN_HEAD && conn_available(conn) == 0)
                    fetch_fail(vm,conn,"`fetch` : pas de réponse de %s",conn->host);
                else
                    fetch_fail(vm,conn,"`fetch` : réponse incomplète de %s",conn->host);
                return;
            }
            fetch_read(vm,conn);
            return;
        default:
            return;
    }
}

/*
    "http://hote:port/chemin?a=1" : l'hôte, le port et la cible. Retourne le problème,
    ou NULL. `tls` dit si l'adresse est en https://.
*/
static const char *http_parse_url(const char *url, Conn *conn, const char **target, char *problem, size_t problem_size){
    size_t scheme = 0;
    if(strncasecmp(url,"https://",8) == 0){
        if(!HTTP_HAS_TLS)
            return "`fetch` : https n'est pas pris en charge, seulement http://";
        conn->tls = true;
        scheme = 8;
        strcpy(conn->port,"443");
    }else if(strncasecmp(url,"http://",7) == 0){
        scheme = 7;
        strcpy(conn->port,"80");
    }else{
        snprintf(problem,problem_size,"`fetch` : l'adresse doit commencer par http:// (`%s`)",url);
        return problem;
    }

    const char *start = url + scheme;
    const char *end = start + strcspn(start,"/?#");
    const char *host_end = end;

    if(*start == '['){
        const char *closing = memchr(start,']',(size_t)(end - start));
        if(closing == NULL)
            goto invalid;
        host_end = closing + 1;
        start += 1;
        if(host_end < end && *host_end == ':')
            snprintf(conn->port,sizeof(conn->port),"%.*s",(int)(end - host_end - 1),host_end + 1);
        host_end = closing;
    }else{
        const char *colon = memchr(start,':',(size_t)(end - start));
        if(colon != NULL){
            snprintf(conn->port,sizeof(conn->port),"%.*s",(int)(end - colon - 1),colon + 1);
            host_end = colon;
        }
    }

    if(host_end == start || (size_t)(host_end - start) >= sizeof(conn->host))
        goto invalid;
    memcpy(conn->host,start,(size_t)(host_end - start));
    conn->host[host_end - start] = '\0';
    *target = *end == '\0' || *end == '#' ? "/" : end;
    return NULL;

invalid:
    snprintf(problem,problem_size,"`fetch` : adresse invalide `%s`",url);
    return problem;
}

static Value fetch_rejected(VM *vm, ast_t *node, const char *message){
    ObjPromise *promise = promise_new(vm);
    vm_push(vm,OBJ_VAL(promise));
    promise_reject(vm,promise,vm_error_value(vm,node,"%s",message));
    vm_pop(vm);
    return OBJ_VAL(promise);
}

/**
 * @brief fetch(url) ou fetch(url, { method, headers, body, timeout, ca }) : une promesse de
 *        { status, ok, statusText, headers, body, url, json() }. Une adresse invalide ou une
 *        connexion impossible rejette la promesse.
 */
static Value http_fetch(VM *vm, int argc, Value *args){
    if(argc != 1 && argc != 2)
        vm_error(vm,"`fetch` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    native_check_type(vm,"fetch",args[0],"str");
    if(argc == 2 && !IS_MAP(args[1]) && !IS_NONE(args[1]))
        vm_error(vm,"`fetch` : les options sont un map, pas %s",value_type_name(args[1]));

    ast_t *node = vm_current_node(vm);
    Value options = argc > 1 ? args[1] : NONE_VAL;
    const char *method = "GET";
    Value headers = NONE_VAL;
    Value body = NONE_VAL;
    const char *ca = NULL;
    double timeout = HTTP_FETCH_TIMEOUT;
    if(IS_MAP(options)){
        Value value = map_get_name(vm,options,"method");
        if(IS_STRING(value))
            method = AS_CSTRING(value);
        headers = map_get_name(vm,options,"headers");
        body = map_get_name(vm,options,"body");
        value = map_get_name(vm,options,"timeout");
        if(IS_NUMBER(value))
            timeout = AS_NUMBER(value);
        value = map_get_name(vm,options,"ca");
        if(IS_STRING(value))
            ca = AS_CSTRING(value);
    }
    (void)ca;

    // La connexion n'existe pas encore pour le GC : rien ici ne déclenche de collecte.
    Conn probe;
    memset(&probe,0,sizeof(probe));
    const char *target = "/";
    char problem[1200];
    const char *bad = http_parse_url(AS_CSTRING(args[0]),&probe,&target,problem,sizeof(problem));
    if(bad != NULL)
        return fetch_rejected(vm,node,bad);

    #ifdef CEFLO_TLS
    SSL_CTX *context = NULL;
    if(probe.tls){
        const char *tls_problem = NULL;
        context = tls_client(ca,&tls_problem);
        if(context == NULL){
            snprintf(problem,sizeof(problem),"`fetch` : certificats illisibles (%s)",tls_problem);
            return fetch_rejected(vm,node,problem);
        }
    }
    #endif

    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    struct addrinfo *addresses = NULL;
    int failure = getaddrinfo(probe.host,probe.port,&hints,&addresses);
    if(failure != 0){
        snprintf(problem,sizeof(problem),"`fetch` : adresse `%s` inconnue (%s)",probe.host,gai_strerror(failure));
        return fetch_rejected(vm,node,problem);
    }

    Conn *conn = conn_new(vm,false,-1);
    Value self = OBJ_VAL(conn->object);
    vm_push(vm,self);
    memcpy(conn->host,probe.host,sizeof(conn->host));
    memcpy(conn->port,probe.port,sizeof(conn->port));
    conn->tls = probe.tls;
    conn->node = node;
    conn->url = args[0];
    conn->timeout = timeout;
    conn->head_request = strcmp(method,"HEAD") == 0;
    conn->addresses = addresses;
    conn->address = addresses;
    conn->saved_errno = ECONNREFUSED;
    conn->promise = promise_new(vm);

    // La requête entière, prête à partir.
    buffer_t *out = &conn->out;
    buffer_t content;
    newBuffer(&content);
    vm_hold(vm,http_release_buffer,&content);
    const char *type = http_body_text(vm,body,&content);

    Buffer_Append_Str(out,method);
    Buffer_Append_Char(out,' ');
    Buffer_Append_Str(out,target);
    Buffer_Append_Str(out," HTTP/1.1\r\nHost: ");
    Buffer_Append_Str(out,conn->host);
    if(strcmp(conn->port,conn->tls ? "443" : "80") != 0){
        Buffer_Append_Char(out,':');
        Buffer_Append_Str(out,conn->port);
    }
    Buffer_Append_Str(out,"\r\n");
    if(!http_headers_contain(headers,"user-agent"))
        Buffer_Append_Str(out,"User-Agent: CeFlo\r\n");
    if(!http_headers_contain(headers,"accept"))
        Buffer_Append_Str(out,"Accept: */*\r\n");
    http_write_headers(vm,out,headers);
    if(type != NULL && !http_headers_contain(headers,"content-type")){
        Buffer_Append_Str(out,"Content-Type: ");
        Buffer_Append_Str(out,type);
        Buffer_Append_Str(out,"\r\n");
    }
    if(type != NULL || strcmp(method,"POST") == 0 || strcmp(method,"PUT") == 0 || strcmp(method,"PATCH") == 0){
        char length[64];
        snprintf(length,sizeof(length),"Content-Length: %zu\r\n",content.size);
        Buffer_Append_Str(out,length);
    }
    Buffer_Append_Str(out,"Connection: close\r\n\r\n");
    Buffer_Append(out,content.data,content.size);
    vm_drop(vm);
    Buffer_Free(&content);

    #ifdef CEFLO_TLS
    if(conn->tls){
        tls_ignore_sigpipe();
        conn->ssl = SSL_new(context);
        // Le certificat doit être celui de l'hôte : son nom, ou son adresse IP.
        unsigned char ip[16];
        bool literal = inet_pton(AF_INET,conn->host,ip) == 1 || inet_pton(AF_INET6,conn->host,ip) == 1;
        if(literal){
            X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(conn->ssl),conn->host);
        }else{
            SSL_set_tlsext_host_name(conn->ssl,conn->host);
            SSL_set1_host(conn->ssl,conn->host);
        }
    }
    #endif

    ObjPromise *promise = conn->promise;
    fetch_connect_next(vm,conn);
    vm_pop(vm);
    return OBJ_VAL(promise);
}


//                          ===================================== $MODULE ==============================================


// http.tls : true si CeFlo a été compilé avec OpenSSL (https:// et serve({ tls })).
void http_define(VM *vm, ObjModule *module){
    natives_module_set(vm,module,"tls",BOOL_VAL(HTTP_HAS_TLS),true);
}


const native_function Http_List[] = {
    {"serve",&http_serve},
    {"fetch",&http_fetch},
    {"router",&http_router},
    {"json",&http_json},
    {"text",&http_text_native},
    {"html",&http_html},
    {"redirect",&http_redirect},
    {"file",&http_file},
    {"static",&http_static},
    {"encode",&http_encode},
    {"decode",&http_decode_native},
    {"parse_query",&http_parse_query_native},
    {NULL,NULL}
};
