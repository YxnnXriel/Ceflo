/**
 * @file http.c
 * @brief le module `http` : un serveur HTTP/1.1 et un client, sans dépendance
 *
 *      import http
 *
 *      var app = http.router()
 *      app.get("/", lfunc(req) { return "Bonjour" })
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
 *      Chaque connexion vit dans sa propre fibre : un gestionnaire qui attend
 *      (await) ne bloque jamais les autres clients. Les sockets ne bloquent
 *      pas : quand il faut attendre des octets, la fibre s'endort avec
 *      async_wait_fd et la boucle d'événements la réveille.
 *
 *      Un gestionnaire reçoit la requête dans un map et retourne la réponse :
 *          "texte"                          200, text/plain
 *          { status, headers, body }        la réponse décrite
 *          un autre map, une liste...       200, le JSON de la valeur
 *          none                             204
 *      Une promesse est attendue d'abord. Une erreur donne une réponse 500.
 *
 *      Seul http:// est pris en charge : https demanderait une bibliothèque TLS.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <limits.h>

#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include "include/modules.h"
#include "include/async.h"
#include "include/error.h"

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


//                          ===================================== $OUTILS ==============================================


static void http_set_nonblocking(int fd){
    int flags = fcntl(fd,F_GETFL,0);
    fcntl(fd,F_SETFL,flags | O_NONBLOCK);
    #ifdef SO_NOSIGPIPE
        int yes = 1;
        setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));
    #endif
}

static void http_release_fd(void *pointer){
    int *fd = pointer;
    if(*fd >= 0)
        close(*fd);
    *fd = -1;
}

static value_t *http_text(const char *text, size_t lenght){
    return makeStringLenght(text,(int)lenght);
}

static void http_lowercase(char *text, size_t lenght){
    for(size_t i = 0; i < lenght; i++)
        text[i] = (char)tolower((unsigned char)text[i]);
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
static value_t *http_decode(const char *text, size_t lenght, bool plus_is_space){
    buffer_t buffer;
    newBuffer(&buffer);
    for(size_t i = 0; i < lenght; i++){
        if(text[i] == '%' && i + 2 < lenght &&
           http_hex_digit(text[i + 1]) >= 0 && http_hex_digit(text[i + 2]) >= 0){
            Buffer_Append_Char(&buffer,(char)(http_hex_digit(text[i + 1]) * 16 + http_hex_digit(text[i + 2])));
            i += 2;
        }else if(text[i] == '+' && plus_is_space){
            Buffer_Append_Char(&buffer,' ');
        }else{
            Buffer_Append_Char(&buffer,text[i]);
        }
    }
    value_t *result = http_text(buffer.data,buffer.size);
    Buffer_Free(&buffer);
    return result;
}

static void http_encode_into(buffer_t *buffer, const char *text, size_t lenght){
    static const char hex[] = "0123456789ABCDEF";
    for(size_t i = 0; i < lenght; i++){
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
static value_t *http_parse_query(const char *text, size_t lenght){
    value_t *query = makeMap();
    size_t start = 0;
    while(start < lenght){
        const char *amp = memchr(text + start,'&',lenght - start);
        size_t end = amp != NULL ? (size_t)(amp - text) : lenght;
        if(end > start){
            const char *equal = memchr(text + start,'=',end - start);
            size_t key_end = equal != NULL ? (size_t)(equal - text) : end;
            value_t *key = http_decode(text + start,key_end - start,true);
            value_t *value = equal != NULL ? http_decode(text + key_end + 1,end - key_end - 1,true) : makeString("");
            Value_map_set(NULL,query,key,value);
        }
        start = end + 1;
    }
    return query;
}


//                          ===================================== $LECTURE ==============================================


/*
    Un lecteur garde les octets reçus mais pas encore lus : une requête peut arriver
    en plusieurs morceaux, et un morceau peut contenir le début de la suivante.
*/
typedef struct{
    visitor_t *visitor;
    int fd;
    buffer_t data;
    size_t start;
    double timeout;
    bool eof;
}http_reader_t;

static void http_reader_init(http_reader_t *reader, visitor_t *visitor, int fd){
    memset(reader,0,sizeof(*reader));
    reader->visitor = visitor;
    reader->fd = fd;
    reader->timeout = HTTP_READ_TIMEOUT;
    newBuffer(&reader->data);
}

static size_t http_available(http_reader_t *reader){
    return reader->data.size - reader->start;
}

// Reçoit d'autres octets. Retourne false à la fin de la connexion, après le délai ou sur une erreur.
static bool http_receive(http_reader_t *reader){
    if(reader->eof)
        return false;

    if(reader->start > 0 && reader->start == reader->data.size){
        reader->data.size = 0;
        reader->start = 0;
    }

    char chunk[16384];
    while(true){
        ssize_t count = recv(reader->fd,chunk,sizeof(chunk),0);
        if(count > 0){
            Buffer_Append(&reader->data,chunk,(size_t)count);
            return true;
        }
        if(count == 0){
            reader->eof = true;
            return false;
        }
        if(errno == EINTR)
            continue;
        if(errno != EAGAIN && errno != EWOULDBLOCK){
            reader->eof = true;
            return false;
        }
        if(async_wait_fd(reader->visitor,NULL,reader->fd,POLLIN,reader->timeout) == 0)
            return false;
    }
}

static bool http_fill(http_reader_t *reader, size_t need){
    while(http_available(reader) < need){
        if(!http_receive(reader))
            return false;
    }
    return true;
}

// Une ligne sans sa fin \r\n ou \n. Retourne false si la connexion se termine avant, ou si la ligne dépasse limit.
static bool http_read_line(http_reader_t *reader, const char **line, size_t *lenght, size_t limit, bool *too_long){
    size_t scanned = 0;
    while(true){
        const char *start = reader->data.data + reader->start;
        const char *newline = memchr(start + scanned,'\n',http_available(reader) - scanned);
        if(newline != NULL){
            size_t size = (size_t)(newline - start);
            reader->start += size + 1;
            if(size > 0 && start[size - 1] == '\r')
                size -= 1;
            *line = start;
            *lenght = size;
            return true;
        }
        scanned = http_available(reader);
        if(scanned > limit){
            if(too_long != NULL)
                *too_long = true;
            return false;
        }
        if(!http_receive(reader))
            return false;
    }
}

// Les en-têtes jusqu'à la ligne vide : { "content-type": "text/plain" }. Les noms sont en minuscules.
static bool http_read_headers(http_reader_t *reader, value_t *headers, bool *too_long){
    size_t total = 0;
    while(true){
        const char *line;
        size_t lenght;
        if(!http_read_line(reader,&line,&lenght,HTTP_HEAD_MAX,too_long))
            return false;
        if(lenght == 0)
            return true;
        total += lenght;
        if(total > HTTP_HEAD_MAX){
            *too_long = true;
            return false;
        }

        const char *colon = memchr(line,':',lenght);
        if(colon == NULL)
            continue;

        size_t name_size = (size_t)(colon - line);
        char *name = ceflo_alloc(name_size + 1);
        memcpy(name,line,name_size);
        http_lowercase(name,name_size);

        const char *value = colon + 1;
        const char *end = line + lenght;
        while(value < end && (*value == ' ' || *value == '\t'))
            value += 1;
        while(end > value && (end[-1] == ' ' || end[-1] == '\t'))
            end -= 1;

        value_t *key = http_text(name,name_size);
        free(name);
        value_t *existing = Value_map_get_name(headers,AS_STRING(key)->str);
        value_t *text = http_text(value,(size_t)(end - value));
        if(existing != NULL && existing->type == STRING){
            buffer_t joined;
            newBuffer(&joined);
            Buffer_Append(&joined,AS_STRING(existing)->str,(size_t)AS_STRING(existing)->lenght);
            Buffer_Append_Str(&joined,", ");
            Buffer_Append(&joined,AS_STRING(text)->str,(size_t)AS_STRING(text)->lenght);
            text = http_text(joined.data,joined.size);
            Buffer_Free(&joined);
        }
        Value_map_set(NULL,headers,key,text);
    }
}

static const char *http_header(value_t *headers, const char *name){
    value_t *value = Value_map_get_name(headers,name);
    return value != NULL && value->type == STRING ? AS_STRING(value)->str : NULL;
}

static bool http_header_has(value_t *headers, const char *name, const char *word){
    const char *value = http_header(headers,name);
    if(value == NULL)
        return false;
    size_t size = strlen(word);
    for(const char *cursor = value; *cursor != '\0'; cursor++){
        if(strncasecmp(cursor,word,size) == 0)
            return true;
    }
    return false;
}

typedef enum{
    BODY_OK,
    BODY_CLOSED,       // la connexion s'est arrêtée avant la fin
    BODY_TOO_LARGE,
    BODY_INVALID,
}body_status;

// Un corps en morceaux : "5\r\nhello\r\n0\r\n\r\n"
static body_status http_read_chunked(http_reader_t *reader, buffer_t *body){
    while(true){
        const char *line;
        size_t lenght;
        if(!http_read_line(reader,&line,&lenght,1024,NULL))
            return BODY_CLOSED;

        size_t size = 0;
        size_t i = 0;
        for(; i < lenght && http_hex_digit(line[i]) >= 0; i++){
            size = size * 16 + (size_t)http_hex_digit(line[i]);
            if(size > HTTP_BODY_MAX)
                return BODY_TOO_LARGE;
        }
        if(i == 0)
            return BODY_INVALID;

        if(size == 0){
            // Les en-têtes de fin sont ignorés.
            while(true){
                if(!http_read_line(reader,&line,&lenght,HTTP_HEAD_MAX,NULL))
                    return BODY_CLOSED;
                if(lenght == 0)
                    return BODY_OK;
            }
        }

        if(body->size + size > HTTP_BODY_MAX)
            return BODY_TOO_LARGE;
        if(!http_fill(reader,size))
            return BODY_CLOSED;
        Buffer_Append(body,reader->data.data + reader->start,size);
        reader->start += size;
        if(!http_read_line(reader,&line,&lenght,16,NULL))
            return BODY_CLOSED;
    }
}

static body_status http_read_body(http_reader_t *reader, value_t *headers, buffer_t *body, bool until_close){
    if(http_header_has(headers,"transfer-encoding","chunked"))
        return http_read_chunked(reader,body);

    const char *length_text = http_header(headers,"content-length");
    if(length_text != NULL){
        char *end = NULL;
        double size = strtod(length_text,&end);
        if(end == length_text || size < 0 || size != floor(size))
            return BODY_INVALID;
        if(size > HTTP_BODY_MAX)
            return BODY_TOO_LARGE;
        if(!http_fill(reader,(size_t)size))
            return BODY_CLOSED;
        Buffer_Append(body,reader->data.data + reader->start,(size_t)size);
        reader->start += (size_t)size;
        return BODY_OK;
    }

    if(!until_close)
        return BODY_OK;

    // Ni longueur ni morceaux : le corps va jusqu'à la fermeture.
    while(true){
        size_t available = http_available(reader);
        if(body->size + available > HTTP_BODY_MAX)
            return BODY_TOO_LARGE;
        Buffer_Append(body,reader->data.data + reader->start,available);
        reader->start += available;
        if(!http_receive(reader))
            return reader->eof ? BODY_OK : BODY_CLOSED;
    }
}


//                          ===================================== $ECRITURE ==============================================


static bool http_send_all(visitor_t *visitor, int fd, const char *data, size_t size){
    size_t sent = 0;
    while(sent < size){
        ssize_t count = send(fd,data + sent,size - sent,MSG_NOSIGNAL);
        if(count > 0){
            sent += (size_t)count;
            continue;
        }
        if(count < 0 && errno == EINTR)
            continue;
        if(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)){
            if(async_wait_fd(visitor,NULL,fd,POLLOUT,HTTP_READ_TIMEOUT) == 0)
                return false;
            continue;
        }
        return false;
    }
    return true;
}

// Le texte d'une valeur d'en-tête : "text/plain", 42...
static void http_header_value(visitor_t *visitor, buffer_t *buffer, value_t *value){
    Value_to_buffer(visitor,buffer,value);
}

static bool http_headers_contain(value_t *headers, const char *name){
    if(headers == NULL || headers->type != MAP)
        return false;
    map_t *map = AS_MAP(headers);
    for(int i = 0; i < map->size; i++){
        value_t *key = map->entries[i].key;
        if(key != NULL && key->type == STRING && strcasecmp(AS_STRING(key)->str,name) == 0)
            return true;
    }
    return false;
}

static void http_write_headers(visitor_t *visitor, buffer_t *out, value_t *headers){
    if(headers == NULL || headers->type != MAP)
        return;
    map_t *map = AS_MAP(headers);
    for(int i = 0; i < map->size; i++){
        if(map->entries[i].key == NULL || map->entries[i].value->type == NONE)
            continue;
        Value_to_buffer(visitor,out,map->entries[i].key);
        Buffer_Append_Str(out,": ");
        http_header_value(visitor,out,map->entries[i].value);
        Buffer_Append_Str(out,"\r\n");
    }
}

/**
 * @brief le corps d'une réponse ou d'une requête : un texte tel quel, sinon son JSON
 *        (et alors un Content-Type JSON s'il n'y en a pas)
 */
static const char *http_body_text(visitor_t *visitor, ast_t *node, value_t *body, buffer_t *out){
    if(body == NULL || body->type == NONE)
        return NULL;
    if(body->type == STRING){
        Buffer_Append(out,AS_STRING(body)->str,(size_t)AS_STRING(body)->lenght);
        return "text/plain; charset=utf-8";
    }
    json_write(visitor,node,out,body,NULL);
    return "application/json; charset=utf-8";
}


//                          ===================================== $REPONSES ==============================================


static bool http_is_response_map(value_t *value){
    if(value->type != MAP)
        return false;
    value_t *status = Value_map_get_name(value,"status");
    return (status != NULL && status->type == NUMBER) || Value_map_get_name(value,"body") != NULL;
}

static value_t *http_make_response(int status, const char *content_type, value_t *body){
    value_t *response = makeMap();
    Value_map_set_name(response,"status",makeNumber(status));
    value_t *headers = makeMap();
    if(content_type != NULL)
        Value_map_set_name(headers,"Content-Type",makeString(content_type));
    Value_map_set_name(response,"headers",headers);
    Value_map_set_name(response,"body",body);
    return response;
}

static int http_status_arg(ast_t *node, const char *name, value_t **args, int argc, int index, int fallback){
    if(argc <= index)
        return fallback;
    Value_check_type(node,name,args[index],NUMBER);
    return (int)AS_NUMBER(args[index]);
}

// json(valeur) ou json(valeur, 201)
static value_t *http_json(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    if(argc != 1 && argc != 2)
        visitor_error(node,"`json` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    buffer_t buffer;
    newBuffer(&buffer);
    error_hold(&buffer,error_release_buffer);
    json_write(visitor,node,&buffer,args[0],NULL);
    error_drop(&buffer);
    value_t *body = http_text(buffer.data,buffer.size);
    Buffer_Free(&buffer);
    return http_make_response(http_status_arg(node,"json",args,argc,1,200),"application/json; charset=utf-8",body);
}

static value_t *http_text_response(ast_t *node, const char *name, value_t **args, int argc, const char *type){
    if(argc != 1 && argc != 2)
        visitor_error(node,"`%s` prend 1 ou 2 arguments, mais en reçoit %d",name,argc);
    Value_check_type(node,name,args[0],STRING);
    return http_make_response(http_status_arg(node,name,args,argc,1,200),type,args[0]);
}

static value_t *http_text_builtin(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return http_text_response(node,"text",args,argc,"text/plain; charset=utf-8");
}

static value_t *http_html(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    return http_text_response(node,"html",args,argc,"text/html; charset=utf-8");
}

// redirect("/ailleurs") ou redirect("/ailleurs", 301)
static value_t *http_redirect(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc != 1 && argc != 2)
        visitor_error(node,"`redirect` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    Value_check_type(node,"redirect",args[0],STRING);
    value_t *response = http_make_response(http_status_arg(node,"redirect",args,argc,1,302),NULL,makeString(""));
    Value_map_set_name(Value_map_get_name(response,"headers"),"Location",args[0]);
    return response;
}

static const char *http_mime_type(const char *path){
    static const struct { const char *extension; const char *type; } types[] = {
        {".html","text/html; charset=utf-8"},
        {".htm","text/html; charset=utf-8"},
        {".css","text/css; charset=utf-8"},
        {".js","text/javascript; charset=utf-8"},
        {".json","application/json; charset=utf-8"},
        {".txt","text/plain; charset=utf-8"},
        {".cf","text/plain; charset=utf-8"},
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

static value_t *http_file_response(const char *path){
    struct stat info;
    char *content = stat(path,&info) == 0 && S_ISREG(info.st_mode) ? readFile(path) : NULL;
    if(content == NULL)
        return http_make_response(404,"text/plain; charset=utf-8",makeString("introuvable"));

    value_t *body = http_text(content,(size_t)info.st_size);
    free(content);
    return http_make_response(200,http_mime_type(path),body);
}

// file("public/index.html") : le fichier avec son Content-Type, ou une réponse 404
static value_t *http_file(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"file",argc,1);
    Value_check_type(node,"file",args[0],STRING);
    return http_file_response(AS_STRING(args[0])->str);
}

/**
 * @brief le gestionnaire de static(dossier) : le fichier du chemin demandé, dans ce dossier.
 *        Avec une route "/public/" suivie d'une étoile, le chemin est ce que capture l'étoile.
 *        Un `..` ne sort jamais du dossier, et un dossier donne son index.html.
 */
static value_t *http_static_handler(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    Value_check_args(node,"static",argc,1);
    value_t *request = args[0];
    value_t *root = visitor->bound;
    if(request->type != MAP)
        visitor_error(node,"`static` attend une requête (un map), pas %s",Value_type_name(request));

    value_t *params = Value_map_get_name(request,"params");
    value_t *wanted = params != NULL && params->type == MAP ? Value_map_get_name(params,"*") : NULL;
    if(wanted == NULL || wanted->type != STRING)
        wanted = Value_map_get_name(request,"path");
    const char *path = wanted != NULL && wanted->type == STRING ? AS_STRING(wanted)->str : "";

    buffer_t full;
    newBuffer(&full);
    Buffer_Append(&full,AS_STRING(root)->str,(size_t)AS_STRING(root)->lenght);

    // Chaque morceau du chemin est ajouté seul : `..` et `.` sont refusés.
    bool refused = wanted != NULL && wanted->type == STRING && strlen(path) != (size_t)AS_STRING(wanted)->lenght;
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

    struct stat info;
    if(!refused && stat(full.data,&info) == 0 && S_ISDIR(info.st_mode))
        Buffer_Append_Str(&full,"/index.html");

    value_t *response = refused ?
        http_make_response(404,"text/plain; charset=utf-8",makeString("introuvable")) : http_file_response(full.data);
    Buffer_Free(&full);
    return response;
}

// static("public") : un gestionnaire qui sert les fichiers du dossier
static value_t *http_static(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"static",argc,1);
    Value_check_type(node,"static",args[0],STRING);
    return makeBuiltinBound("static",&http_static_handler,args[0]);
}

static value_t *http_encode(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"encode",argc,1);
    Value_check_type(node,"encode",args[0],STRING);
    buffer_t buffer;
    newBuffer(&buffer);
    http_encode_into(&buffer,AS_STRING(args[0])->str,(size_t)AS_STRING(args[0])->lenght);
    value_t *result = http_text(buffer.data,buffer.size);
    Buffer_Free(&buffer);
    return result;
}

static value_t *http_decode_builtin(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"decode",argc,1);
    Value_check_type(node,"decode",args[0],STRING);
    return http_decode(AS_STRING(args[0])->str,(size_t)AS_STRING(args[0])->lenght,false);
}

// parse_query("a=1&b=2") : { a: "1", b: "2" }
static value_t *http_parse_query_builtin(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"parse_query",argc,1);
    Value_check_type(node,"parse_query",args[0],STRING);
    const char *text = AS_STRING(args[0])->str;
    size_t lenght = (size_t)AS_STRING(args[0])->lenght;
    if(lenght > 0 && text[0] == '?'){
        text += 1;
        lenght -= 1;
    }
    return http_parse_query(text,lenght);
}

// req.json() et reponse.json() : le corps lu comme du JSON
static value_t *http_body_json(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)args;
    Value_check_args(node,"json",argc,0);
    value_t *body = visitor->bound;
    if(body == NULL || body->type != STRING)
        return makeNone();
    return json_parse_text(node,AS_STRING(body)->str,AS_STRING(body)->lenght);
}


//                          ===================================== $ROUTEUR ==============================================


/*
    Un routeur garde ses routes dans une liste : [ méthode , motif , gestionnaire , ... ]
    "/users/:id" capture un morceau, "/fichiers/" suivi de * capture tout le reste.
*/
typedef struct{
    value_t *routes;
    value_t *middlewares;  // appelés avant les routes : une réponse autre que none arrête la requête
    value_t *fallback;     // le gestionnaire quand rien ne correspond, ou NULL
}http_router_t;

static void router_trace(void *data){
    http_router_t *router = data;
    gc_mark_value(router->routes);
    gc_mark_value(router->middlewares);
    gc_mark_value(router->fallback);
}

static void router_destroy(void *data){
    free(data);
}

static value_t *router_method(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc, const char *method);
static value_t *router_get(visitor_t *v, ast_t *n, value_t *s, value_t **a, int c){ return router_method(v,n,s,a,c,"GET"); }
static value_t *router_post(visitor_t *v, ast_t *n, value_t *s, value_t **a, int c){ return router_method(v,n,s,a,c,"POST"); }
static value_t *router_put(visitor_t *v, ast_t *n, value_t *s, value_t **a, int c){ return router_method(v,n,s,a,c,"PUT"); }
static value_t *router_patch(visitor_t *v, ast_t *n, value_t *s, value_t **a, int c){ return router_method(v,n,s,a,c,"PATCH"); }
static value_t *router_delete(visitor_t *v, ast_t *n, value_t *s, value_t **a, int c){ return router_method(v,n,s,a,c,"DELETE"); }
static value_t *router_all(visitor_t *v, ast_t *n, value_t *s, value_t **a, int c){ return router_method(v,n,s,a,c,"*"); }
static value_t *router_handle(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc);
static value_t *router_fallback(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc);
static value_t *router_use(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc);

static const native_method_t router_methods[] = {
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

static const native_class_t router_class = {
    .name = "Router",
    .trace = router_trace,
    .destroy = router_destroy,
    .methods = router_methods,
};

static value_t *http_router(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;(void)args;
    Value_check_args(node,"router",argc,0);
    http_router_t *router = ceflo_alloc(sizeof(*router));
    value_t *self = makeNative(&router_class,router);
    router->routes = makeList();
    router->middlewares = makeList();
    return self;
}

static bool http_is_callable(value_t *value){
    return value->type == FUNCTION || value->type == BUILTIN || IS_NATIVE(value,&router_class);
}

static value_t *router_method(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc, const char *method){
    (void)visitor;
    Value_check_args(node,method,argc,2);
    Value_check_type(node,method,args[0],STRING);
    if(!http_is_callable(args[1]))
        visitor_error(node,"une route attend une fonction, pas %s",Value_type_name(args[1]));

    http_router_t *router = AS_NATIVE(self);
    Value_list_append(router->routes,makeString(method));
    Value_list_append(router->routes,args[0]);
    Value_list_append(router->routes,args[1]);
    return self;
}

static value_t *router_fallback(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"fallback",argc,1);
    if(!http_is_callable(args[0]))
        visitor_error(node,"`fallback` attend une fonction, pas %s",Value_type_name(args[0]));
    ((http_router_t*)AS_NATIVE(self))->fallback = args[0];
    return self;
}

// use(f) : f(req) passe avant chaque route. Si elle retourne autre chose que none, c'est la réponse.
static value_t *router_use(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"use",argc,1);
    if(!http_is_callable(args[0]))
        visitor_error(node,"`use` attend une fonction, pas %s",Value_type_name(args[0]));
    Value_list_append(((http_router_t*)AS_NATIVE(self))->middlewares,args[0]);
    return self;
}

// Compare "/users/:id" à "/users/42". Retourne les paramètres, ou NULL si le chemin ne correspond pas.
static value_t *router_match(value_t *pattern_value, const char *path, size_t path_size){
    const char *pattern = AS_STRING(pattern_value)->str;
    size_t pattern_size = (size_t)AS_STRING(pattern_value)->lenght;
    value_t *params = makeMap();

    size_t p = 0, q = 0;
    while(true){
        while(p < pattern_size && pattern[p] == '/') p++;
        while(q < path_size && path[q] == '/') q++;

        if(p >= pattern_size)
            return q >= path_size ? params : NULL;

        size_t p_end = p;
        while(p_end < pattern_size && pattern[p_end] != '/') p_end++;

        if(pattern[p] == '*'){
            Value_map_set_name(params,"*",http_decode(path + q,path_size - q,false));
            return params;
        }

        if(q >= path_size)
            return NULL;
        size_t q_end = q;
        while(q_end < path_size && path[q_end] != '/') q_end++;

        if(pattern[p] == ':'){
            value_t *name = http_text(pattern + p + 1,p_end - p - 1);
            Value_map_set(NULL,params,name,http_decode(path + q,q_end - q,false));
        }else if(p_end - p != q_end - q || memcmp(pattern + p,path + q,p_end - p) != 0){
            return NULL;
        }
        p = p_end;
        q = q_end;
    }
}

static value_t *http_call_handler(visitor_t *visitor, ast_t *node, value_t *handler, value_t *request);

/**
 * @brief trouve la route de la requête et appelle son gestionnaire, avec req.params rempli.
 *        Un chemin connu avec une autre méthode donne 405, un chemin inconnu 404.
 */
static value_t *router_dispatch(visitor_t *visitor, ast_t *node, value_t *self, value_t *request){
    http_router_t *router = AS_NATIVE(self);
    if(request->type != MAP)
        visitor_error(node,"`handle` attend une requête (un map), pas %s",Value_type_name(request));

    value_t *method_value = Value_map_get_name(request,"method");
    value_t *path_value = Value_map_get_name(request,"path");
    const char *method = method_value != NULL && method_value->type == STRING ? AS_STRING(method_value)->str : "GET";
    const char *path = path_value != NULL && path_value->type == STRING ? AS_STRING(path_value)->str : "/";
    size_t path_size = strlen(path);
    bool path_known = false;

    // Les middlewares sont attendus un par un : ils peuvent être async.
    list_t *middlewares = AS_LIST(router->middlewares);
    for(int i = 0; i < middlewares->Size; i++){
        value_t *answer = async_await(visitor,node,http_call_handler(visitor,node,middlewares->Item[i],request));
        if(answer->type != NONE)
            return answer;
    }

    list_t *routes = AS_LIST(router->routes);
    for(int i = 0; i + 2 < routes->Size; i += 3){
        value_t *params = router_match(routes->Item[i + 1],path,path_size);
        if(params == NULL)
            continue;
        path_known = true;

        const char *route_method = AS_STRING((value_t*)routes->Item[i])->str;
        bool same = strcmp(route_method,"*") == 0 || strcmp(route_method,method) == 0 ||
            (strcmp(route_method,"GET") == 0 && strcmp(method,"HEAD") == 0);
        if(!same)
            continue;

        Value_map_set_name(request,"params",params);
        return http_call_handler(visitor,node,routes->Item[i + 2],request);
    }

    if(router->fallback != NULL)
        return http_call_handler(visitor,node,router->fallback,request);
    if(path_known)
        return http_make_response(405,"text/plain; charset=utf-8",makeString("méthode non autorisée"));
    return http_make_response(404,"text/plain; charset=utf-8",makeString("introuvable"));
}

static value_t *router_handle(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc){
    Value_check_args(node,"handle",argc,1);
    return router_dispatch(visitor,node,self,args[0]);
}

static value_t *http_call_handler(visitor_t *visitor, ast_t *node, value_t *handler, value_t *request){
    if(IS_NATIVE(handler,&router_class))
        return router_dispatch(visitor,node,handler,request);
    return visitor_call(visitor,node,handler,&request,1);
}


//                          ===================================== $SERVEUR ==============================================


typedef struct HTTP_CONNECTION{
    int fd;
    bool idle;                         // attend la requête suivante
    struct HTTP_SERVER *server;
    struct HTTP_CONNECTION *previous;
    struct HTTP_CONNECTION *next;
}http_connection_t;

typedef struct HTTP_SERVER{
    int fd;
    int port;
    bool closed;
    value_t *self;
    value_t *handler;
    async_watch_t *watch;
    http_connection_t *connections;
    struct HTTP_SERVER *next;          // les serveurs ouverts
}http_server_t;

static http_server_t *open_servers;

static void server_trace(void *data){
    gc_mark_value(((http_server_t*)data)->handler);
}

static void server_close(http_server_t *server){
    if(server->closed)
        return;
    server->closed = true;
    async_unwatch(server->watch);
    close(server->fd);

    for(http_server_t **link = &open_servers; *link != NULL; link = &(*link)->next){
        if(*link == server){
            *link = server->next;
            break;
        }
    }

    // Les connexions qui attendent une nouvelle requête se terminent tout de suite.
    for(http_connection_t *connection = server->connections; connection != NULL; connection = connection->next){
        if(connection->idle)
            shutdown(connection->fd,SHUT_RDWR);
    }
}

static void server_destroy(void *data){
    http_server_t *server = data;
    server_close(server);
    free(server);
}

static value_t *server_get(value_t *self, const char *name){
    http_server_t *server = AS_NATIVE(self);
    if(strcmp(name,"port") == 0)
        return makeNumber(server->port);
    if(strcmp(name,"closed") == 0)
        return makeBool(server->closed);
    return NULL;
}

static value_t *server_method_close(visitor_t *visitor, ast_t *node, value_t *self, value_t **args, int argc){
    (void)visitor;(void)args;
    Value_check_args(node,"close",argc,0);
    server_close(AS_NATIVE(self));
    return makeNone();
}

static void server_to_buffer(visitor_t *visitor, buffer_t *buffer, value_t *self){
    (void)visitor;
    http_server_t *server = AS_NATIVE(self);
    char text[64];
    snprintf(text,sizeof(text),"<Server %d%s>",server->port,server->closed ? " fermé" : "");
    Buffer_Append_Str(buffer,text);
}

static const native_method_t server_methods[] = {
    {"close",&server_method_close},
    {NULL,NULL},
};

static const native_class_t server_class = {
    .name = "Server",
    .trace = server_trace,
    .destroy = server_destroy,
    .get = server_get,
    .to_buffer = server_to_buffer,
    .methods = server_methods,
};

// Un serveur ouvert reste en vie, même si le script ne le garde dans aucune variable.
static void http_mark(void){
    for(http_server_t *server = open_servers; server != NULL; server = server->next)
        gc_mark_value(server->self);
}

static value_t *http_build_request(http_reader_t *reader, const char *line, size_t lenght, value_t **headers_out, bool *bad){
    const char *space = memchr(line,' ',lenght);
    const char *second = space != NULL ? memchr(space + 1,' ',lenght - (size_t)(space + 1 - line)) : NULL;
    if(space == NULL || second == NULL || space == line){
        *bad = true;
        return NULL;
    }

    value_t *request = makeMap();
    Value_map_set_name(request,"method",http_text(line,(size_t)(space - line)));

    const char *target = space + 1;
    size_t target_size = (size_t)(second - target);
    Value_map_set_name(request,"url",http_text(target,target_size));
    Value_map_set_name(request,"version",http_text(second + 1,lenght - (size_t)(second + 1 - line)));

    const char *question = memchr(target,'?',target_size);
    size_t path_size = question != NULL ? (size_t)(question - target) : target_size;
    Value_map_set_name(request,"path",http_decode(target,path_size,false));
    Value_map_set_name(request,"query",question != NULL ?
        http_parse_query(question + 1,target_size - path_size - 1) : makeMap());
    Value_map_set_name(request,"params",makeMap());

    value_t *headers = makeMap();
    Value_map_set_name(request,"headers",headers);
    bool too_long = false;
    if(!http_read_headers(reader,headers,&too_long)){
        *bad = too_long;
        return NULL;
    }

    *headers_out = headers;
    return request;
}

static bool http_send_simple(visitor_t *visitor, int fd, int status, const char *text){
    char head[256];
    int size = snprintf(head,sizeof(head),"HTTP/1.1 %d %s\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",status,http_reason(status),strlen(text),text);
    return http_send_all(visitor,fd,head,(size_t)size);
}

/**
 * @brief écrit la réponse d'un gestionnaire : status, en-têtes, corps
 */
static void http_write_response(visitor_t *visitor, value_t *result, bool head_only, bool keep_alive, buffer_t *out){
    int status = 200;
    value_t *headers = NULL;
    value_t *body = result;

    if(result->type == NONE){
        status = 204;
    }else if(http_is_response_map(result)){
        value_t *status_value = Value_map_get_name(result,"status");
        if(status_value != NULL && status_value->type == NUMBER)
            status = (int)AS_NUMBER(status_value);
        headers = Value_map_get_name(result,"headers");
        body = Value_map_get_name(result,"body");
    }

    if(status < 100 || status > 999)
        status = 500;

    buffer_t content;
    newBuffer(&content);
    error_hold(&content,error_release_buffer);
    const char *type = http_body_text(visitor,NULL,body,&content);
    error_drop(&content);

    char line[128];
    snprintf(line,sizeof(line),"HTTP/1.1 %d %s\r\n",status,http_reason(status));
    Buffer_Append_Str(out,line);
    http_write_headers(visitor,out,headers);
    if(type != NULL && !http_headers_contain(headers,"content-type")){
        Buffer_Append_Str(out,"Content-Type: ");
        Buffer_Append_Str(out,type);
        Buffer_Append_Str(out,"\r\n");
    }
    if(!http_headers_contain(headers,"content-length") && status != 204 && status != 304){
        snprintf(line,sizeof(line),"Content-Length: %zu\r\n",content.size);
        Buffer_Append_Str(out,line);
    }
    Buffer_Append_Str(out,keep_alive ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n");
    if(!head_only && status != 204 && status != 304)
        Buffer_Append(out,content.data,content.size);
    Buffer_Free(&content);
}

// Le gestionnaire, puis sa promesse. Une erreur donne 500 et s'affiche sur la sortie d'erreur.
static value_t *http_run_handler(visitor_t *visitor, http_server_t *server, value_t *request){
    scope_t *scope = visitor->scope;
    size_t mark = gc_temp_mark();

    try_frame_t frame;
    error_try_push(&frame);
    if(setjmp(frame.jump) == 0){
        value_t *result = http_call_handler(visitor,NULL,server->handler,request);
        result = async_await(visitor,NULL,result);
        error_try_pop(&frame);
        return result;
    }

    value_t *error = frame.error;
    visitor->scope = scope;
    visitor->signal = SIGNAL_NONE;
    gc_temp_reset(mark);
    gc_temp_push(request);
    gc_temp_push(error);
    value_t *message = error->type == MAP ? Value_map_get_name(error,"message") : NULL;
    fflush(stdout);
    fprintf(stderr,"http: erreur dans le gestionnaire : ");
    Value_print(visitor,stderr,message != NULL ? message : error);
    fprintf(stderr,"\n");
    return http_make_response(500,"text/plain; charset=utf-8",makeString("erreur interne du serveur"));
}

static void http_connection_job(visitor_t *visitor, void *data){
    http_connection_t *connection = data;
    http_server_t *server = connection->server;
    gc_temp_push(server->self);
    size_t mark = gc_temp_mark();

    http_reader_t reader;
    http_reader_init(&reader,visitor,connection->fd);
    error_hold(&reader.data,error_release_buffer);

    while(!server->closed || http_available(&reader) > 0){
        gc_temp_reset(mark);

        const char *line = NULL;
        size_t lenght = 0;
        connection->idle = true;
        reader.timeout = HTTP_IDLE_TIMEOUT;
        bool too_long = false;
        bool got_line = http_read_line(&reader,&line,&lenght,HTTP_HEAD_MAX,&too_long);
        connection->idle = false;
        reader.timeout = HTTP_READ_TIMEOUT;
        if(!got_line){
            if(too_long)
                http_send_simple(visitor,connection->fd,431,"en-têtes trop longs");
            break;
        }
        if(lenght == 0)
            continue;    // des lignes vides entre deux requêtes sont tolérées

        value_t *headers = NULL;
        bool bad = false;
        value_t *request = http_build_request(&reader,line,lenght,&headers,&bad);
        if(request == NULL){
            if(bad)
                http_send_simple(visitor,connection->fd,400,"requête invalide");
            break;
        }

        if(http_header_has(headers,"expect","100-continue"))
            http_send_all(visitor,connection->fd,"HTTP/1.1 100 Continue\r\n\r\n",25);

        buffer_t body;
        newBuffer(&body);
        body_status status = http_read_body(&reader,headers,&body,false);
        if(status != BODY_OK){
            Buffer_Free(&body);
            if(status == BODY_TOO_LARGE)
                http_send_simple(visitor,connection->fd,413,"corps trop long");
            else if(status == BODY_INVALID)
                http_send_simple(visitor,connection->fd,400,"corps invalide");
            break;
        }
        value_t *body_value = http_text(body.data,body.size);
        Buffer_Free(&body);
        Value_map_set_name(request,"body",body_value);
        Value_map_set_name(request,"json",makeBuiltinBound("json",&http_body_json,body_value));

        value_t *version = Value_map_get_name(request,"version");
        bool http10 = version != NULL && strcmp(AS_STRING(version)->str,"HTTP/1.0") == 0;
        bool keep_alive = http10 ? http_header_has(headers,"connection","keep-alive") :
            !http_header_has(headers,"connection","close");

        value_t *result = http_run_handler(visitor,server,request);
        keep_alive = keep_alive && !server->closed;

        const char *method = AS_STRING(Value_map_get_name(request,"method"))->str;
        buffer_t out;
        newBuffer(&out);
        error_hold(&out,error_release_buffer);
        http_write_response(visitor,result,strcmp(method,"HEAD") == 0,keep_alive,&out);
        bool sent = http_send_all(visitor,connection->fd,out.data,out.size);
        error_drop(&out);
        Buffer_Free(&out);

        if(!sent || !keep_alive)
            break;
    }

    error_drop(&reader.data);
    Buffer_Free(&reader.data);
    close(connection->fd);

    if(connection->previous != NULL)
        connection->previous->next = connection->next;
    else
        server->connections = connection->next;
    if(connection->next != NULL)
        connection->next->previous = connection->previous;
    free(connection);
}

static void http_on_accept(async_watch_t *watch, void *data, short revents){
    (void)watch;(void)revents;
    http_server_t *server = data;

    while(!server->closed){
        int fd = accept(server->fd,NULL,NULL);
        if(fd < 0)
            return;
        http_set_nonblocking(fd);
        int yes = 1;
        setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes));

        http_connection_t *connection = ceflo_alloc(sizeof(*connection));
        connection->fd = fd;
        connection->server = server;
        connection->next = server->connections;
        if(server->connections != NULL)
            server->connections->previous = connection;
        server->connections = connection;

        async_spawn_job(http_connection_job,connection);
    }
}

/**
 * @brief serve(8080, gestionnaire) ou serve({ port: 8080, host: "127.0.0.1" }, gestionnaire)
 *        Le serveur écoute tout de suite et le programme reste en vie tant qu'il est ouvert.
 *        Le port 0 en choisit un libre : serveur.port le donne.
 */
static value_t *http_serve(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    Value_check_args(node,"serve",argc,2);

    double port = 0;
    const char *host = "0.0.0.0";
    if(args[0]->type == NUMBER){
        port = AS_NUMBER(args[0]);
    }else if(args[0]->type == MAP){
        value_t *port_value = Value_map_get_name(args[0],"port");
        value_t *host_value = Value_map_get_name(args[0],"host");
        if(port_value != NULL && port_value->type == NUMBER)
            port = AS_NUMBER(port_value);
        if(host_value != NULL && host_value->type == STRING)
            host = AS_STRING(host_value)->str;
    }else{
        visitor_error(node,"`serve` attend un port ou { port, host }, pas %s",Value_type_name(args[0]));
    }
    if(port < 0 || port > 65535 || port != floor(port))
        visitor_error(node,"`serve` : le port %g n'existe pas",port);
    if(!http_is_callable(args[1]))
        visitor_error(node,"`serve` attend une fonction ou un routeur, pas %s",Value_type_name(args[1]));

    char port_text[16];
    snprintf(port_text,sizeof(port_text),"%d",(int)port);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE};
    struct addrinfo *address = NULL;
    int problem = getaddrinfo(host,port_text,&hints,&address);
    if(problem != 0)
        visitor_error(node,"`serve` : adresse `%s` inconnue (%s)",host,gai_strerror(problem));

    int fd = socket(address->ai_family,address->ai_socktype | SOCK_CLOEXEC,address->ai_protocol);
    int yes = 1;
    if(fd >= 0)
        setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes));
    if(fd < 0 || bind(fd,address->ai_addr,address->ai_addrlen) != 0 || listen(fd,512) != 0){
        int saved = errno;
        if(fd >= 0)
            close(fd);
        freeaddrinfo(address);
        visitor_error(node,"`serve` : impossible d'écouter sur le port %d : %s",(int)port,strerror(saved));
    }
    freeaddrinfo(address);
    http_set_nonblocking(fd);

    struct sockaddr_storage bound;
    socklen_t bound_size = sizeof(bound);
    getsockname(fd,(struct sockaddr*)&bound,&bound_size);
    int real_port = bound.ss_family == AF_INET6 ?
        ntohs(((struct sockaddr_in6*)&bound)->sin6_port) : ntohs(((struct sockaddr_in*)&bound)->sin_port);

    http_server_t *server = ceflo_alloc(sizeof(*server));
    server->fd = fd;
    server->port = real_port;
    server->handler = args[1];
    server->self = makeNative(&server_class,server);
    server->watch = async_watch(fd,POLLIN,http_on_accept,server);
    server->next = open_servers;
    open_servers = server;
    return server->self;
}


//                          ===================================== $CLIENT ==============================================


typedef struct{
    char host[256];
    char port[8];
    const char *target;      // le chemin et la requête : "/a?b=1"
}http_url_t;

static void http_parse_url(ast_t *node, const char *url, http_url_t *parsed){
    if(strncasecmp(url,"https://",8) == 0)
        visitor_error(node,"`fetch` : https n'est pas pris en charge, seulement http://");
    if(strncasecmp(url,"http://",7) != 0)
        visitor_error(node,"`fetch` : l'adresse doit commencer par http:// (`%s`)",url);

    const char *start = url + 7;
    const char *end = start + strcspn(start,"/?#");
    const char *host_end = end;
    strcpy(parsed->port,"80");

    if(*start == '['){
        const char *closing = memchr(start,']',(size_t)(end - start));
        if(closing == NULL)
            visitor_error(node,"`fetch` : adresse invalide `%s`",url);
        host_end = closing + 1;
        start += 1;
        if(host_end < end && *host_end == ':')
            snprintf(parsed->port,sizeof(parsed->port),"%.*s",(int)(end - host_end - 1),host_end + 1);
        host_end = closing;
    }else{
        const char *colon = memchr(start,':',(size_t)(end - start));
        if(colon != NULL){
            snprintf(parsed->port,sizeof(parsed->port),"%.*s",(int)(end - colon - 1),colon + 1);
            host_end = colon;
        }
    }

    if(host_end == start || (size_t)(host_end - start) >= sizeof(parsed->host))
        visitor_error(node,"`fetch` : adresse invalide `%s`",url);
    memcpy(parsed->host,start,(size_t)(host_end - start));
    parsed->host[host_end - start] = '\0';
    parsed->target = *end == '\0' || *end == '#' ? "/" : end;
}

static int http_connect(visitor_t *visitor, ast_t *node, http_url_t *url, double timeout){
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    struct addrinfo *addresses = NULL;
    int problem = getaddrinfo(url->host,url->port,&hints,&addresses);
    if(problem != 0)
        visitor_error(node,"`fetch` : adresse `%s` inconnue (%s)",url->host,gai_strerror(problem));

    int saved = ECONNREFUSED;
    for(struct addrinfo *address = addresses; address != NULL; address = address->ai_next){
        int fd = socket(address->ai_family,address->ai_socktype | SOCK_CLOEXEC,address->ai_protocol);
        if(fd < 0){
            saved = errno;
            continue;
        }
        http_set_nonblocking(fd);

        if(connect(fd,address->ai_addr,address->ai_addrlen) != 0){
            if(errno != EINPROGRESS){
                saved = errno;
                close(fd);
                continue;
            }
            error_hold(&fd,http_release_fd);
            int ready = async_wait_fd(visitor,node,fd,POLLOUT,timeout);
            error_drop(&fd);
            int failure = 0;
            socklen_t size = sizeof(failure);
            if(ready == 0)
                failure = ETIMEDOUT;
            else
                getsockopt(fd,SOL_SOCKET,SO_ERROR,&failure,&size);
            if(failure != 0){
                saved = failure;
                close(fd);
                continue;
            }
        }

        freeaddrinfo(addresses);
        int yes = 1;
        setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes));
        return fd;
    }

    freeaddrinfo(addresses);
    visitor_error(node,"`fetch` : connexion impossible à %s:%s (%s)",url->host,url->port,strerror(saved));
}

/**
 * @brief le travail de fetch, dans sa propre fibre : une erreur ici rejette la promesse
 */
static value_t *http_fetch_run(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    value_t *url_value = args[0];
    value_t *options = argc > 1 ? args[1] : makeNone();

    const char *method = "GET";
    value_t *headers = NULL;
    value_t *body = NULL;
    double timeout = HTTP_FETCH_TIMEOUT;
    if(options->type == MAP){
        value_t *value = Value_map_get_name(options,"method");
        if(value != NULL && value->type == STRING)
            method = AS_STRING(value)->str;
        headers = Value_map_get_name(options,"headers");
        body = Value_map_get_name(options,"body");
        value = Value_map_get_name(options,"timeout");
        if(value != NULL && value->type == NUMBER)
            timeout = AS_NUMBER(value);
    }

    http_url_t url;
    http_parse_url(node,AS_STRING(url_value)->str,&url);

    buffer_t out;
    newBuffer(&out);
    error_hold(&out,error_release_buffer);

    buffer_t content;
    newBuffer(&content);
    error_hold(&content,error_release_buffer);
    const char *type = http_body_text(visitor,node,body,&content);

    Buffer_Append_Str(&out,method);
    Buffer_Append_Char(&out,' ');
    Buffer_Append_Str(&out,url.target);
    Buffer_Append_Str(&out," HTTP/1.1\r\nHost: ");
    Buffer_Append_Str(&out,url.host);
    if(strcmp(url.port,"80") != 0){
        Buffer_Append_Char(&out,':');
        Buffer_Append_Str(&out,url.port);
    }
    Buffer_Append_Str(&out,"\r\n");
    if(!http_headers_contain(headers,"user-agent"))
        Buffer_Append_Str(&out,"User-Agent: CeFlo\r\n");
    if(!http_headers_contain(headers,"accept"))
        Buffer_Append_Str(&out,"Accept: */*\r\n");
    http_write_headers(visitor,&out,headers);
    if(type != NULL && !http_headers_contain(headers,"content-type")){
        Buffer_Append_Str(&out,"Content-Type: ");
        Buffer_Append_Str(&out,type);
        Buffer_Append_Str(&out,"\r\n");
    }
    if(type != NULL || strcmp(method,"POST") == 0 || strcmp(method,"PUT") == 0 || strcmp(method,"PATCH") == 0){
        char length[64];
        snprintf(length,sizeof(length),"Content-Length: %zu\r\n",content.size);
        Buffer_Append_Str(&out,length);
    }
    Buffer_Append_Str(&out,"Connection: close\r\n\r\n");
    Buffer_Append(&out,content.data,content.size);
    error_drop(&content);
    Buffer_Free(&content);

    int fd = http_connect(visitor,node,&url,timeout);
    error_hold(&fd,http_release_fd);

    if(!http_send_all(visitor,fd,out.data,out.size))
        visitor_error(node,"`fetch` : l'envoi de la requête à %s a échoué",url.host);
    error_drop(&out);
    Buffer_Free(&out);

    http_reader_t reader;
    http_reader_init(&reader,visitor,fd);
    reader.timeout = timeout;
    error_hold(&reader.data,error_release_buffer);

    const char *line = NULL;
    size_t lenght = 0;
    value_t *response_headers = makeMap();
    int status = 0;
    bool too_long = false;

    // Les réponses 1xx annoncent seulement la suite.
    do{
        if(!http_read_line(&reader,&line,&lenght,HTTP_HEAD_MAX,&too_long))
            visitor_error(node,"`fetch` : pas de réponse de %s",url.host);
        const char *space = memchr(line,' ',lenght);
        if(lenght < 12 || strncmp(line,"HTTP/",5) != 0 || space == NULL)
            visitor_error(node,"`fetch` : réponse invalide de %s",url.host);
        status = atoi(space + 1);
        response_headers = makeMap();
        if(!http_read_headers(&reader,response_headers,&too_long))
            visitor_error(node,"`fetch` : réponse incomplète de %s",url.host);
    }while(status >= 100 && status < 200);

    buffer_t response_body;
    newBuffer(&response_body);
    error_hold(&response_body,error_release_buffer);
    body_status read = BODY_OK;
    if(strcmp(method,"HEAD") != 0 && status != 204 && status != 304)
        read = http_read_body(&reader,response_headers,&response_body,true);
    if(read == BODY_TOO_LARGE)
        visitor_error(node,"`fetch` : la réponse de %s est trop longue",url.host);
    if(read != BODY_OK)
        visitor_error(node,"`fetch` : réponse incomplète de %s",url.host);

    value_t *response = makeMap();
    Value_map_set_name(response,"status",makeNumber(status));
    Value_map_set_name(response,"ok",makeBool(status >= 200 && status < 300));
    Value_map_set_name(response,"statusText",makeString(http_reason(status)));
    Value_map_set_name(response,"headers",response_headers);
    value_t *body_value = http_text(response_body.data,response_body.size);
    Value_map_set_name(response,"body",body_value);
    Value_map_set_name(response,"url",url_value);
    Value_map_set_name(response,"json",makeBuiltinBound("json",&http_body_json,body_value));

    error_drop(&response_body);
    Buffer_Free(&response_body);
    error_drop(&reader.data);
    Buffer_Free(&reader.data);
    error_drop(&fd);
    close(fd);
    return response;
}

/**
 * @brief fetch(url) ou fetch(url, { method, headers, body, timeout }) : une promesse de
 *        { status, ok, statusText, headers, body, url, json() }
 */
static value_t *http_fetch(visitor_t *visitor, ast_t *node, value_t **args, int argc){
    (void)visitor;
    if(argc != 1 && argc != 2)
        visitor_error(node,"`fetch` prend 1 ou 2 arguments, mais en reçoit %d",argc);
    Value_check_type(node,"fetch",args[0],STRING);
    if(argc == 2 && args[1]->type != MAP && args[1]->type != NONE)
        visitor_error(node,"`fetch` : les options sont un map, pas %s",Value_type_name(args[1]));

    return async_spawn(makeBuiltin("fetch",&http_fetch_run),args,argc);
}


//                          ===================================== $MODULE ==============================================


static const module_function_t Http_List[] = {
    {"serve",&http_serve},
    {"fetch",&http_fetch},
    {"router",&http_router},
    {"json",&http_json},
    {"text",&http_text_builtin},
    {"html",&http_html},
    {"redirect",&http_redirect},
    {"file",&http_file},
    {"static",&http_static},
    {"encode",&http_encode},
    {"decode",&http_decode_builtin},
    {"parse_query",&http_parse_query_builtin},
    {NULL,NULL}
};

void http_define_all(visitor_t *visitor, scope_t *scope){
    (void)visitor;
    Value_register_class(&server_class);
    Value_register_class(&router_class);
    gc_add_marker(http_mark);
    modules_define_functions(scope,Http_List);
}
