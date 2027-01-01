#include "pslink.h"
#include "picohttpparser.h"
#include <signal.h>
#include <sys/select.h>

#define HEAD_SIZE (8192u)
#define BODY_SIZE (530u * 1024u)
int should_stop;
static uint32_t peers[12];
static size_t peer_count;
static unsigned short selected_port = PORT_DEFAULT;

static bool lan(uint32_t addr) {
    unsigned a = addr >> 24, b = (addr >> 16) & 255;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || addr == 0x7f000001u;
}

static bool load_access(void) {
    char text[1024];
    if (read_small(STATE "/peers.txt", text, sizeof(text)) < 1)
        return false;
    bool port_seen = false;
    char *ctx = NULL;
    for (char *p = strtok_r(text, "\r\n", &ctx); p; p = strtok_r(NULL, "\r\n", &ctx)) {
        if (!strncmp(p, "port=", 5)) {
            if (port_seen || !p[5] || strspn(p + 5, "0123456789") != strlen(p + 5))
                return false;
            port_seen = true;
            char *end = NULL;
            long n = strtol(p + 5, &end, 10);
            if (*end || n < 1024 || n > 65535 || n == PM_PORT || n == SM_PORT)
                return false;
            selected_port = (unsigned short)n;
            continue;
        }
        struct in_addr addr;
        if (peer_count == COUNT(peers) || inet_pton(AF_INET, p, &addr) != 1 || !lan(ntohl(addr.s_addr)))
            return false;
        peers[peer_count++] = addr.s_addr;
    }
    return peer_count > 0;
}

static bool allowed(uint32_t addr) {
    for (size_t i = 0; i < peer_count; ++i)
        if (peers[i] == addr)
            return true;
    return false;
}

static void limits(int sock, int seconds) {
    struct timeval t = {.tv_sec = seconds};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
}

static bool send_all(int sock, const void *data, size_t len) {
    const char *p = data;
    while (len) {
        ssize_t n = send(sock, p, len, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool same(const char *s, size_t len, const char *name) {
    return s && len == strlen(name) && !strncasecmp(s, name, len);
}

static bool length_of(const char *p, size_t n, size_t max, size_t *out) {
    size_t r = 0;
    if (!n || n > 9)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9')
            return false;
        r = r * 10 + (unsigned)(p[i] - '0');
        if (r > max)
            return false;
    }
    *out = r;
    return true;
}

static void answer(int client, int status, J *obj) {
    char *text = cJSON_PrintUnformatted(obj);
    DROP(obj);
    if (!text)
        return;
    char header[320];
    size_t length = strlen(text);
    if (path_format(header, sizeof(header),
                    "HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\n"
                    "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                    "Connection: close\r\nContent-Length: %zu\r\n\r\n",
                    status, status == 200 ? "OK" : "Bad Request", length) &&
        send_all(client, header, strlen(header)))
        send_all(client, text, length);
    free(text);
}

static J *dispatch(Request *r) {
    /* 旧版本的试探请求不能当作执行命令。 */
    if (ITEM(r->body, "ticket") || ITEM(r->body, "preview") || ITEM(r->body, "confirm") ||
        ITEM(r->body, "apply"))
        return error_msg("input", "不支持旧版操作参数，请升级客户端");
    if (IS(r->path, API "health")) {
        J *result = success("health");
        STR(result, "service", "ps5-link");
        STR(result, "version", VERSION);
        NUM(result, "port", selected_port);
        NUM(result, "api", 1);
        NUM(result, "wire", 3);
        J *features = OBJ();
        BOOL(features, "receipts", true);
        BOOL(features, "resumable_upload", true);
        BOOL(features, "log_snapshot", true);
        PUT(result, "capabilities", features);
        BOOL(result, "single_endpoint", true);
        BOOL(result, "appearance_pending", appearance_pending());
        BOOL(result, "build_pending", build_pending());
#ifdef PSL_TEST
        BOOL(result, "simulation", true);
#endif
        return result;
    }
    if (IS(r->path, API "services")) {
        J *result = success("services");
        BOOL(result, "payload_manager", pm_ready());
        BOOL(result, "game_library", sm_ready("list_games"));
        return result;
    }
    if (IS(r->path, API "exit")) {
        should_stop = 1;
        return success("exit");
    }
    if (!strncmp(r->path, API "build/", sizeof(API "build/") - 1))
        return build_api(r);
    if (build_pending() &&
        (IS(r->path, API "game/launch") || IS(r->path, API "file/begin") || IS(r->path, API "file/commit") ||
         IS(r->path, API "file/delete") || IS(r->path, API "file/move") || IS(r->path, API "file/chmod") ||
         IS(r->path, API "package/install") || IS(r->path, API "package/uninstall") ||
         IS(r->path, API "appearance/rename") || IS(r->path, API "appearance/image") ||
         IS(r->path, API "appearance/restore") || IS(r->path, API "save/restore")))
        return error_msg("conflict", "测试版本切换未完成，请先检查 build list 和 build recover");
    /* 未完成的还原需要先回查。仍可查询、关闭当前游戏和恢复。 */
    if ((IS(r->path, API "game/launch") || IS(r->path, API "package/install") ||
         IS(r->path, API "package/uninstall") || IS(r->path, API "payload/launch")) &&
        save_protection_active())
        return error_msg("conflict", "还原状态未确认，请先核对 save pending");
    if ((IS(r->path, API "game/launch") || IS(r->path, API "package/install") ||
         IS(r->path, API "package/uninstall") || IS(r->path, API "save/restore")) &&
        appearance_pending())
        return error_msg("conflict", "请先处理未完成的外观还原");
    if (!strncmp(r->path, API "appearance/", sizeof(API "appearance/") - 1))
        return appearance_api(r);
    if (!strncmp(r->path, API "game/", sizeof(API "game/") - 1))
        return game_api(r);
    if (!strncmp(r->path, API "package/", sizeof(API "package/") - 1))
        return package_api(r);
    if (!strncmp(r->path, API "payload/", sizeof(API "payload/") - 1))
        return payload_api(r);
    if (!strncmp(r->path, API "save/", sizeof(API "save/") - 1))
        return save_api(r);
    if (!strncmp(r->path, API "file/", sizeof(API "file/") - 1))
        return file_api(r);
    return error_msg("route", "未定义的操作");
}

/* 串行处理请求。在发送前保留原回执，断线后只允许原来源按编号和操作名查询。 */
typedef struct {
    char id[33], path[72];
    char *json;
    uint32_t peer;
    time_t created;
} Receipt;
static Receipt receipts[16];
static size_t next_receipt;

static Receipt *find_receipt(uint32_t peer, const char *id) {
    time_t now = time(NULL);
    for (size_t i = 0; i < COUNT(receipts); i++) {
        Receipt *rec = receipts + i;
        if (!*rec->id)
            continue;
        if (now < rec->created || now - rec->created > 300) {
            free(rec->json);
            *rec = (Receipt){0};
        } else if (peer == rec->peer && IS(id, rec->id))
            return rec;
    }
    return NULL;
}

static J *handle_operation(Request *r, const char *id) {
    if (IS(r->path, API "receipt")) {
        const char *key = strval(r->body, "id"), *op = strval(r->body, "operation");
        Receipt *rec = find_receipt(r->peer, key);
        if (*id || !rec || !rec->json || !IS(rec->path, op))
            return error_msg("missing", "无匹配回执");
        J *body = cJSON_Parse(rec->json);
        if (!body)
            return error_msg("io", "回执无法读取");
        J *out = success("receipt");
        STR(out, "operation", op);
        STR(out, "id", key);
        PUT(out, "result", body);
        return out;
    }
    if (!*id)
        return dispatch(r);
    if (find_receipt(r->peer, id))
        return error_msg("conflict", "请求编号已使用，请回查原回执");
    if (strncmp(r->path, API, strlen(API)))
        return error_msg("route", "请求路径无效");
    J *result = dispatch(r);
    Receipt *rec = &receipts[next_receipt++ % COUNT(receipts)];
    free(rec->json);
    *rec = (Receipt){.peer = r->peer, .created = time(NULL)};
    strcpy(rec->id, id);
    strcpy(rec->path, r->path + strlen(API));
    rec->json = cJSON_PrintUnformatted(result);
    if (rec->json && strlen(rec->json) > 65536) {
        free(rec->json);
        rec->json = NULL;
    }
    return result;
}

/* 每个连接仅处理一条有限大小的 JSON 请求，拒绝页面跨站请求和跳转。 */
static bool handle(int client, uint32_t addr) {
    size_t total = 0, nhead = 0, method_len = 0, path_len = 0;
    int parsed = -2, minor = 0;
    struct phr_header h[32];
    const char *method = NULL, *raw = NULL;
    char *buf = malloc(HEAD_SIZE + BODY_SIZE + 1);
    if (!buf)
        return false;
    bool ok = false;
    time_t started = time(NULL);
    while (parsed == -2 && total < HEAD_SIZE && time(NULL) - started < 8) {
        ssize_t n = recv(client, buf + total, HEAD_SIZE - total, 0);
        if (n <= 0)
            goto end;
        size_t prev = total;
        total += (size_t)n;
        nhead = COUNT(h);
        parsed =
            phr_parse_request(buf, total, &method, &method_len, &raw, &path_len, &minor, h, &nhead, prev);
    }
    if (parsed <= 0 || !same(method, method_len, "POST") || path_len >= 72 || path_len < 5 || raw[0] != '/' ||
        minor != 1)
        goto end;
    char path[72], request_id[33] = {0};
    memcpy(path, raw, path_len);
    path[path_len] = 0;
    if (strspn(path, "abcdefghijklmnopqrstuvwxyz0123456789-/") != path_len)
        goto end;
    struct sockaddr_in local;
    socklen_t local_size = sizeof(local);
    char ip[INET_ADDRSTRLEN], host[40];
    if (getsockname(client, (struct sockaddr *)&local, &local_size) ||
        !inet_ntop(AF_INET, &local.sin_addr, ip, sizeof(ip)) ||
        !path_format(host, sizeof(host), "%s:%hu", ip, selected_port))
        goto end;
    bool proto = false, content = false, dest = false, has_length = false;
    size_t length = 0;
    for (size_t i = 0; i < nhead; ++i) {
        const char *field = h[i].name, *v = h[i].value;
        size_t nl = h[i].name_len, vl = h[i].value_len;
        if (!field || same(field, nl, "Origin") || same(field, nl, "Referer") ||
            same(field, nl, "Transfer-Encoding") || same(field, nl, "Expect"))
            goto end;
        if (same(field, nl, "Content-Length")) {
            if (has_length || !length_of(v, vl, BODY_SIZE, &length))
                goto end;
            has_length = true;
        }
        if (same(field, nl, "Content-Type")) {
            if (content || !same(v, vl, "application/json"))
                goto end;
            content = true;
        }
        if (same(field, nl, "X-PSLink-Request")) {
            if (*request_id || vl != 32)
                goto end;
            memcpy(request_id, v, 32);
            if (strspn(request_id, "0123456789abcdef") != 32)
                goto end;
        }
        if (same(field, nl, "X-PSLink")) {
            if (proto || !same(v, vl, "3"))
                goto end;
            proto = true;
        }
        if (same(field, nl, "Host")) {
            if (dest || !same(v, vl, host))
                goto end;
            dest = true;
        }
    }
    if (!content || !proto || !dest || !has_length || length < 2 || total > (size_t)parsed + length)
        goto end;
    while (total < (size_t)parsed + length) {
        if (time(NULL) - started > 10)
            goto end;
        ssize_t n = recv(client, buf + total, (size_t)parsed + length - total, 0);
        if (n <= 0)
            goto end;
        total += (size_t)n;
    }
    buf[total] = 0;
    if (memchr(buf + parsed, 0, length) || strstr(buf + parsed, "\\u0000"))
        goto end;
    J *body = cJSON_ParseWithOpts(buf + parsed, NULL, 1);
    if (!unique_keys(body)) {
        DROP(body);
        goto end;
    }
    Request request = {.path = path, .body = body, .peer = addr};
    J *result = handle_operation(&request, request_id);
    DROP(body);
    answer(client, 200, result ? result : error_msg("memory", "服务资源不足"));
    ok = true;
end:
    free(buf);
    return ok;
}

int serve(void) {
    if (!safe_dir(STATE) || !load_access())
        return 2;
    signal(SIGPIPE, SIG_IGN);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0)
        return 3;
    int enabled = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(selected_port)};
#ifdef PSL_TEST
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
    if (bind(listener, (struct sockaddr *)&local, sizeof(local)) || listen(listener, 8)) {
        close(listener);
        return 4;
    }
    while (!should_stop) {
        struct sockaddr_in peer = {0};
        socklen_t size = sizeof(peer);
        int fd = accept(listener, (struct sockaddr *)&peer, &size);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (allowed(peer.sin_addr.s_addr)) {
            limits(fd, 6);
            if (!handle(fd, peer.sin_addr.s_addr))
                answer(fd, 400, error_msg("request", "请求头或正文格式无效"));
        }
        close(fd);
    }
    close_upload();
    for (size_t i = 0; i < COUNT(receipts); i++)
        free(receipts[i].json);
    close(listener);
    return 0;
}

int main(void) {
    return serve();
}
