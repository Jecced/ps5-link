#include "pslink.h"
#ifdef PSL_TEST
#include <sys/statvfs.h>
#else
#include <sys/mount.h>
#endif

bool space_for(const char *path, uint64_t bytes) {
#ifdef PSL_TEST
    if (access(STATE "/simulate-low-space", F_OK) == 0)
        return false;
    struct statvfs space;
    if (statvfs(path, &space))
        return false;
#else
    struct statfs space;
    if (statfs(path, &space) || space.f_bavail < 0)
        return false;
#endif
    return (uint64_t)space.f_bavail * space.f_bsize >= bytes + 128u * 1024u * 1024u;
}

bool regular_file(const char *file, off_t *size) {
    struct stat s;
    if (lstat(file, &s) || !S_ISREG(s.st_mode) || s.st_nlink != 1 || s.st_size < 0)
        return false;
    if (size)
        *size = s.st_size;
    return true;
}

/* 查询时区分未创建的目录和无法访问的目录，避免查询写入或静默跳过异常。 */
int directory_state(const char *path) {
    struct stat st;
    if (lstat(path, &st))
        return errno == ENOENT ? 0 : -1;
    return S_ISDIR(st.st_mode) ? 1 : -1;
}

bool safe_dir(const char *path) {
    return directory_state(path) == 1;
}

bool make_directory(const char *path) {
    return (!mkdir(path, 0700) || errno == EEXIST) && safe_dir(path);
}

bool path_format(char *dst, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(dst, cap, fmt, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < cap;
}

int read_small(const char *path, char *buf, size_t cap) {
    off_t n = 0;
    if (!regular_file(path, &n) || (uint64_t)n >= cap)
        return -1;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return -1;
    ssize_t got = read(fd, buf, cap);
    close(fd);
    if (got != n || memchr(buf, 0, (size_t)n))
        return -1;
    buf[n] = 0;
    return (int)n;
}

static bool write_all(int fd, const void *data, size_t size) {
    const unsigned char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        size -= (size_t)n;
        p += n;
    }
    return true;
}

bool store_new(const char *path, const void *data, size_t size) {
    int fd = open(path, O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return false;
    bool ok = write_all(fd, data, size) && !fsync(fd);
    if (close(fd))
        ok = false;
    if (!ok)
        unlink(path);
    return ok;
}

bool store_json(const char *path, J *value) {
    char *raw = cJSON_PrintUnformatted(value);
    if (!raw)
        return false;
    bool ok = store_new(path, raw, strlen(raw));
    free(raw);
    return ok;
}

J *read_json(const char *path) {
    char *buf = malloc(128 * 1024);
    if (!buf)
        return NULL;
    int n = read_small(path, buf, 128 * 1024);
    J *obj = n > 0 ? cJSON_ParseWithOpts(buf, NULL, 1) : NULL;
    free(buf);
    if (!unique_keys(obj)) {
        DROP(obj);
        return NULL;
    }
    return obj;
}

static void hex(const uint8_t *data, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = digits[data[i] >> 4];
        out[2 * i + 1] = digits[data[i] & 15];
    }
    out[2 * n] = 0;
}

void digest(const void *p, size_t n, char out[65]) {
    uint8_t bytes[32];
    calc_sha_256(bytes, p, n);
    hex(bytes, 32, out);
}

bool random_hex(char out[33]) {
    unsigned char data[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, data, sizeof(data));
    close(fd);
    if (n != (ssize_t)sizeof(data))
        return false;
    hex(data, sizeof(data), out);
    return true;
}

bool file_digest(const char *p, char hash[65], uint64_t *size) {
    if (!regular_file(p, NULL))
        return false;
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    bool ok = fd_digest(fd, hash, size);
    close(fd);
    return ok;
}

/* 描述符由调用方持有，使用新打开的文件，读取后不关闭。 */
bool fd_digest(int fd, char hash[65], uint64_t *size) {
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0)
        return false;
    off_t expected = st.st_size;
    struct Sha_256 state;
    uint8_t raw[32];
    sha_256_init(&state, raw);
    size_t chunk = 256 * 1024;
    uint8_t *buf = malloc(chunk);
    uint64_t count = 0;
    ssize_t n = -1;
    while (buf && (n = read(fd, buf, chunk)) > 0) {
        sha_256_write(&state, buf, (size_t)n);
        count += (uint64_t)n;
    }
    free(buf);
    if (n != 0 || count != (uint64_t)expected)
        return false;
    sha_256_close(&state);
    hex(raw, 32, hash);
    if (size)
        *size = count;
    return true;
}

bool copy_verify(const char *from, const char *to, const char *expected) {
    if (!regular_file(from, NULL))
        return false;
    int src = open(from, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (src < 0)
        return false;
    int dst = open(to, O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL, 0600);
    if (dst < 0) {
        close(src);
        return false;
    }
    size_t chunk = 128 * 1024;
    void *buf = malloc(chunk);
    ssize_t n = -1;
    while (buf && (n = read(src, buf, chunk)) > 0)
        if (!write_all(dst, buf, (size_t)n))
            break;
    bool ok = n == 0 && !fsync(dst);
    if (close(dst))
        ok = false;
    free(buf);
    close(src);
    char hash[65];
    ok = ok && file_digest(to, hash, NULL) && IS(expected, hash);
    if (!ok)
        unlink(to);
    return ok;
}

bool is_hash(const char *s) {
    return s && strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}
bool is_title(const char *s) {
    return s && strlen(s) == 9 && (!strncmp(s, "PPSA", 4) || !strncmp(s, "CUSA", 4)) &&
           strspn(s + 4, "0123456789") == 5;
}
bool safe_component(const char *n) {
    if (!n || !*n || n[0] == '.' || strlen(n) > 160 || strpbrk(n, "/\\:%\r\n"))
        return false;
    for (const unsigned char *p = (const unsigned char *)n; *p; ++p)
        if (*p < 32 || *p == 127)
            return false;
    return true;
}
const char *strval(const J *j, const char *key) {
    const J *v = ITEM(j, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
int integer(const J *obj, const char *key, int fallback) {
    const J *item = ITEM(obj, key);
    return cJSON_IsNumber(item) && item->valuedouble == (double)item->valueint ? item->valueint : fallback;
}
bool unique_keys(J *obj) {
    if (!cJSON_IsObject(obj))
        return false;
    int count = 0;
    J *p;
    EACH (p, obj) {
        if (!p->string || ++count > 100)
            return false;
        for (J *q = p->next; q; q = q->next)
            if (q->string && IS(p->string, q->string))
                return false;
    }
    return true;
}

J *error_msg(const char *code, const char *msg) {
    J *obj = OBJ();
    BOOL(obj, "ok", false);
    STR(obj, "code", code);
    STR(obj, "message", msg);
    return obj;
}

J *success(const char *action) {
    J *obj = OBJ();
    BOOL(obj, "ok", true);
    STR(obj, "action", action);
    return obj;
}

J *unconfirmed(const char *msg) {
    J *e = error_msg("uncertain", msg);
    BOOL(e, "check_before_retry", true);
    return e;
}

/* 变更必须先预览。同一客户端、参数和目标当前状态全部一致时只消费一次。 */
typedef struct {
    uint32_t peer;
    char token[33];
    char sum[65];
    time_t expiry;
} Confirmation;
static Confirmation tickets[12];
static unsigned next_ticket;

bool authorized(Request *r, J *plan, J **out) {
    char *serialized = cJSON_PrintUnformatted(plan);
    if (!serialized) {
        DROP(plan);
        *out = error_msg("memory", "无法生成操作预览");
        return false;
    }
    char hash[65];
    digest(serialized, strlen(serialized), hash);
    free(serialized);
    const char *provided = strval(r->body, "ticket");
    time_t now = time(NULL);
    if (!ITEM(r->body, "ticket")) {
        Confirmation *slot = &tickets[next_ticket++ % COUNT(tickets)];
        memset(slot, 0, sizeof(*slot));
        if (!random_hex(slot->token)) {
            DROP(plan);
            *out = error_msg("entropy", "无法生成预览编号");
            return false;
        }
        slot->peer = r->peer;
        slot->expiry = now + 120;
        memcpy(slot->sum, hash, sizeof(hash));
        *out = success("preview");
        PUT(*out, "plan", plan);
        STR(*out, "ticket", slot->token);
        NUM(*out, "expires_in", 120);
        return false;
    }
    DROP(plan);
    for (size_t i = 0; i < COUNT(tickets); ++i) {
        Confirmation *slot = &tickets[i];
        if (!*provided || !IS(slot->token, provided) || r->peer != slot->peer)
            continue;
        bool valid = now <= slot->expiry && slot->expiry - now <= 120 && IS(hash, slot->sum);
        memset(slot, 0, sizeof(*slot));
        if (valid)
            return true;
        break;
    }
    *out = error_msg("stale", "预览已过期、已使用或目标有变化，请重新预览");
    return false;
}
