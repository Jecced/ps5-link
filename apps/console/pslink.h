#ifndef PSLINK_H
#define PSLINK_H
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "cJSON.h"
#include "sha-256.h"

#define VERSION "0.5.5"
#define API "/v1/"
#define PORT_DEFAULT 9230
#ifdef PSL_TEST
#define DATA "./data"
#define USER "./user"
#define PM_PORT 18084
#define SM_PORT 18101
#else
#define DATA "/data"
#define USER "/user"
#define PM_PORT 8084
#define SM_PORT 10101
#endif
#define STATE DATA "/ps5-link"
#define SLOT_DIR DATA "/pldmgr/payloads/local"
#define COUNT(arr) (sizeof(arr) / sizeof((arr)[0]))
#define IS(s, lit) (strcmp((s), (lit)) == 0)
#define J cJSON
#define ITEM cJSON_GetObjectItemCaseSensitive
#define OBJ cJSON_CreateObject
#define ARR cJSON_CreateArray
#define PUT cJSON_AddItemToObject
#define ADD cJSON_AddItemToArray
#define STR cJSON_AddStringToObject
#define NUM cJSON_AddNumberToObject
#define BOOL cJSON_AddBoolToObject
#define DROP cJSON_Delete
#define EACH cJSON_ArrayForEach
#define ARRAY cJSON_IsArray
#define TRUEVAL cJSON_IsTrue

typedef struct {
    const char *path;
    J *body;
    uint32_t peer;
} Request;

typedef struct {
    int raw;
    int app;
    char title[32];
} Snapshot;

typedef struct {
    int status;
    char *data;
    size_t size;
} HttpReply;

extern int should_stop;
bool space_for(const char *path, uint64_t bytes);
bool regular_file(const char *file, off_t *size);
int directory_state(const char *path);
bool safe_dir(const char *path);
bool make_directory(const char *path);
bool path_format(char *dst, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int read_small(const char *path, char *buf, size_t cap);
bool store_new(const char *path, const void *data, size_t size);
bool store_json(const char *path, J *value);
J *read_json(const char *path);
void digest(const void *p, size_t n, char out[65]);
bool prefix_digest(int fd, uint64_t length, char hash[65]);
bool fd_digest(int fd, char hash[65], uint64_t *size);
bool file_digest(const char *p, char hash[65], uint64_t *size);
bool copy_verify(const char *from, const char *to, const char *expected);
bool is_hash(const char *s);
bool is_title(const char *s);
bool safe_component(const char *n);
const char *strval(const J *j, const char *key);
int integer(const J *obj, const char *key, int fallback);
bool unique_keys(J *obj);
J *error_msg(const char *code, const char *msg);
J *success(const char *action);
J *unconfirmed(const char *msg);
bool random_hex(char out[33]);
HttpReply service(bool manager, bool post, const char *route, const void *payload, size_t size,
                  const char *content_type);
J *pm_get(const char *route);
J *sm_post(const char *route, J *owned_body);
bool pm_ready(void);
bool sm_ready(const char *capability);
int snapshot(Snapshot *s);
bool game_idle(void);
bool title_idle(const char *target);
bool read_sfo_id(const char *path, char id[10]);
bool save_protection_active(void);
bool appearance_pending(void);
J *appearance_api(Request *r);
J *game_api(Request *r);
J *package_api(Request *r);
J *payload_api(Request *r);
J *save_api(Request *r);
typedef struct {
    char name[512], tag[65];
    struct stat st;
    mode_t wanted;
    bool changed;
} TreeItem;

J *prepare_parent(TreeItem *parent, const char *name, mode_t add, const struct stat *expected);
J *finish_parent(TreeItem *parent, J *result, bool destination);
J *file_failure(J *out, const char *path, const char *phase, int err);
bool game_path(char out[512], const char *name, bool directory);
bool build_pending(void);
J *build_api(Request *r);
void object_tag(const struct stat *st, char tag[65]);
J *get_chunk(Request *r, const char *path, bool tail, const char *expected_tag);
J *file_api(Request *r);
void close_upload(void);
int serve(void);
#endif
