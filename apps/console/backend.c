#include "pslink.h"
#include "picohttpparser.h"
#define SERVICE_LIMIT (6u * 1024u * 1024u)

/* 只向主机本地的两个既有应用发送固定业务请求，不接受外部 URL。 */
HttpReply service(bool manager, bool post, const char *route, const void *payload, size_t size,
                  const char *content_type) {
    HttpReply out = {0};
    if (!route || route[0] != '/' || strpbrk(route, "\r\n ") || size > 1024 * 1024 || (size && !payload))
        return out;
    unsigned port = manager ? PM_PORT : SM_PORT;
    char head[1024];
    if (!path_format(head, sizeof(head),
                     "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\nContent-Length: %zu\r\n"
                     "Content-Type: %s\r\n%s\r\n",
                     post ? "POST" : "GET", route, port, size, content_type,
                     manager ? "X-PLDMGR-Request: 1\r\n" : ""))
        return out;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return out;
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons((unsigned short)port)};
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval t = {.tv_sec = 15};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
    size_t cap = 16384, n = 0;
    char *buf = malloc(cap + 1);
    if (!buf || connect(fd, (struct sockaddr *)&local, sizeof(local)))
        goto end;
    for (int i = 0; i < 2; ++i) {
        size_t remain = i ? size : strlen(head);
        const char *p = i ? (const char *)payload : head;
        while (remain) {
            ssize_t sent = send(fd, p, remain, 0);
            if (sent <= 0)
                goto end;
            remain -= (size_t)sent;
            p += sent;
        }
    }
    for (;;) {
        if (n == cap) {
            if (cap >= SERVICE_LIMIT)
                goto end;
            cap *= 2;
            if (cap > SERVICE_LIMIT)
                cap = SERVICE_LIMIT;
            char *tmp = realloc(buf, cap + 1);
            if (!tmp)
                goto end;
            buf = tmp;
        }
        ssize_t got = recv(fd, buf + n, cap - n, 0);
        if (got < 0)
            goto end;
        if (!got)
            break;
        n += (size_t)got;
    }
    int minor, status;
    const char *message;
    size_t msglen;
    struct phr_header headers[64];
    size_t count = COUNT(headers);
    int parsed = phr_parse_response(buf, n, &minor, &status, &message, &msglen, headers, &count, 0);
    if (parsed <= 0)
        goto end;
    size_t body_size = n - (size_t)parsed;
    bool chunked = false;
    for (size_t i = 0; i < count; ++i) {
        const struct phr_header *h = &headers[i];
        if (!h->name)
            goto end;
        if (h->name_len == 14 && !strncasecmp(h->name, "Content-Length", 14)) {
            char num[16] = {0};
            if (h->value_len >= sizeof(num))
                goto end;
            memcpy(num, h->value, h->value_len);
            if (!*num || strspn(num, "0123456789") != h->value_len || strtoul(num, NULL, 10) != body_size)
                goto end;
        } else if (h->name_len == 17 && !strncasecmp(h->name, "Transfer-Encoding", 17)) {
            if (h->value_len != 7 || strncasecmp(h->value, "chunked", 7))
                goto end;
            chunked = true;
        }
    }
    memmove(buf, buf + parsed, body_size);
    if (chunked) {
        struct phr_chunked_decoder decoder = {0};
        decoder.consume_trailer = 1;
        if (phr_decode_chunked(&decoder, buf, &body_size) != 0)
            goto end;
    }
    buf[body_size] = 0;
    out.status = status;
    out.size = body_size;
    out.data = buf;
    buf = NULL;
end:
    free(buf);
    close(fd);
    return out;
}

J *pm_get(const char *route) {
    HttpReply rep = service(true, false, route, NULL, 0, "application/json");
    J *obj = rep.status == 200 ? cJSON_ParseWithOpts(rep.data, NULL, 1) : NULL;
    free(rep.data);
    return obj;
}

bool pm_ready(void) {
    HttpReply rep = service(true, false, "/version", NULL, 0, "application/json");
    bool valid = rep.status == 200 && rep.size >= 5 && !memcmp(rep.data, "0.6.6", 5) &&
                 strspn(rep.data + 5, "\r\n") == rep.size - 5;
    free(rep.data);
    return valid;
}

J *sm_post(const char *route, J *owned_body) {
    char *raw = cJSON_PrintUnformatted(owned_body);
    DROP(owned_body);
    if (!raw)
        return NULL;
    HttpReply rep = service(false, true, route, raw, strlen(raw), "application/json");
    free(raw);
    J *data = rep.status == 200 ? cJSON_ParseWithOpts(rep.data, NULL, 1) : NULL;
    free(rep.data);
    if (integer(data, "status", -1) != 0) {
        DROP(data);
        return NULL;
    }
    return data;
}

bool sm_ready(const char *capability) {
    J *version = sm_post("/api/v1/version", OBJ());
    bool ok = false;
    if (integer(version, "api_version", -1) == 1) {
        J *s;
        EACH (s, ITEM(version, "capabilities")) {
            if (cJSON_IsString(s) && IS(s->valuestring, capability)) {
                ok = true;
                break;
            }
        }
    }
    DROP(version);
    return ok;
}
