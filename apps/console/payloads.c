#include "pslink.h"
#include "addons.h"

typedef struct {
    const char *name;
    const char *sha;
    const char *unit;
    const char *file;
} Module;
static const Module catalog[] = {{"pslinkclock", CLOCK_HASH, "unix_seconds", "pslinkclock.elf"},
                                 {"pslinkspace", SPACE_HASH, "available_bytes", "pslinkspace.elf"}};

#define MAX_ITEMS 48
#define MAX_SLOT 112
typedef struct {
    char rows[MAX_ITEMS][MAX_SLOT];
    unsigned count;
    bool enabled;
} Order;

/* 本地普通应用由机主在主机端登记，工作区上传不能改变许可。
   名称与文件名分别校验，兼容文件名带版本号的既有应用。 */
#define MAX_LOCAL 32
static struct {
    Module info;
    char name[64], file[96], hash[65];
} local_apps[MAX_LOCAL];
static size_t local_count;

static bool ordinary(const char *s) {
    static const char *reserved[] = {"system",
                                     "kstuff",
                                     "elfldr",
                                     "shadowmountplus",
                                     "nanodns",
                                     "ps5upload",
                                     "pslink",
                                     "ps5-account-tools",
                                     "ps5-date-time-sync",
                                     "pldmgr",
                                     "pslinkclock",
                                     "pslinkspace"};
    if (!*s || strlen(s) >= 64 || strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789_-") != strlen(s))
        return false;
    for (size_t i = 0; i < COUNT(reserved); i++)
        if (IS(s, reserved[i]))
            return false;
    return true;
}
static bool slot_name(const char *name);
static bool read_local_apps(void) {
    const char *path = STATE "/approved-apps.json";
    local_count = 0;
    struct stat st;
    if (lstat(path, &st))
        return errno == ENOENT;
    J *doc = read_json(path), *arr = ITEM(doc, "apps"), *it;
    bool ok = ARRAY(arr);
    EACH (it, arr) {
        const char *id = strval(it, "module"), *file = strval(it, "filename"), *hash = strval(it, "sha256");
        size_t n = strlen(file);
        if (!ok || !unique_keys(it) || !ordinary(id) || !is_hash(hash) || n < 5 || n >= 96 ||
            !safe_component(file) || !slot_name(file) || strchr(file, '!') || !IS(file + n - 4, ".elf") ||
            local_count == MAX_LOCAL) {
            ok = false;
            break;
        }
        for (size_t i = 0; i < local_count; i++)
            if (IS(local_apps[i].name, id) || !strcasecmp(local_apps[i].file, file))
                ok = false;
        if (!ok)
            break;
        size_t i = local_count++;
        strcpy(local_apps[i].name, id);
        strcpy(local_apps[i].file, file);
        strcpy(local_apps[i].hash, hash);
        local_apps[i].info = (Module){local_apps[i].name, local_apps[i].hash, NULL, local_apps[i].file};
    }
    DROP(doc);
    if (!ok)
        local_count = 0;
    return ok;
}
static const Module *lookup(const char *id) {
    for (size_t i = 0; i < COUNT(catalog); ++i)
        if (IS(id, catalog[i].name))
            return &catalog[i];
    for (size_t i = 0; i < local_count; i++)
        if (IS(id, local_apps[i].name))
            return &local_apps[i].info;
    return NULL;
}
static int index_of(const Order *order, const char *name) {
    for (unsigned i = 0; i < order->count; ++i)
        if (IS(order->rows[i], name))
            return (int)i;
    return -1;
}
static bool slot_name(const char *name) {
    return name && *name && strlen(name) < MAX_SLOT && !strstr(name, "..") &&
           strspn(name, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz./_-!") ==
               strlen(name);
}
static bool parse_order(Order *order, const J *raw) {
    if (!cJSON_IsBool(ITEM(raw, "AUTOLOAD_ENABLED")) || !cJSON_IsString(ITEM(raw, "AUTOLOAD_LIST")))
        return false;
    const char *text = strval(raw, "AUTOLOAD_LIST");
    if (strlen(text) > 1023 || *text == ',' || strstr(text, ",,") || (*text && text[strlen(text) - 1] == ','))
        return false;
    *order = (Order){.enabled = TRUEVAL(ITEM(raw, "AUTOLOAD_ENABLED"))};
    char buf[1024], *ctx = NULL;
    memcpy(buf, text, strlen(text) + 1);
    for (char *p = strtok_r(buf, ",", &ctx); p; p = strtok_r(NULL, ",", &ctx)) {
        if (order->count >= MAX_ITEMS || !slot_name(p) || (p[0] != '!' && index_of(order, p) >= 0))
            return false;
        memcpy(order->rows[order->count++], p, strlen(p) + 1);
    }
    return true;
}
static bool fetch_order(Order *out) {
    J *raw = pm_get("/get_config");
    bool ok = parse_order(out, raw);
    DROP(raw);
    return ok;
}
static bool equal_order(const Order *a, const Order *b) {
    if (a->enabled != b->enabled || a->count != b->count)
        return false;
    for (unsigned i = 0; i < a->count; ++i)
        if (!IS(a->rows[i], b->rows[i]))
            return false;
    return true;
}
static J *order_array(const Order *order) {
    J *a = ARR();
    for (unsigned i = 0; i < order->count; ++i)
        ADD(a, cJSON_CreateString(order->rows[i]));
    return a;
}
static bool app_entry(const char *slot) {
    return (!strncmp(slot, "local/", 6) && lookup(slot + 6)) || IS(slot, "local/web-file-mgr") ||
           IS(slot, "local/hearbridge") || IS(slot, "local/wfm") || IS(slot, "local/pslink") ||
           IS(slot, "local/pslinkspace") || IS(slot, "local/pslinkclock");
}
static bool join_order(const Order *order, char text[1024]) {
    size_t n = 0;
    text[0] = 0;
    for (unsigned i = 0; i < order->count; ++i) {
        size_t len = strlen(order->rows[i]);
        if (n + (i > 0) + len >= 1024)
            return false;
        if (i)
            text[n++] = ',';
        memcpy(text + n, order->rows[i], len + 1);
        n += len;
    }
    return true;
}
static J *payload_list(const Order *order) {
    J *raw = pm_get("/list_payloads");
    if (!ARRAY(ITEM(raw, "items"))) {
        DROP(raw);
        return error_msg("manager", "无法获取主机应用目录");
    }
    J *items = ARR(), *it;
    EACH (it, ITEM(raw, "items")) {
        const char *slot = strval(it, "slot");
        J *item = OBJ();
        STR(item, "slot", slot);
        STR(item, "name", strval(it, "filename"));
        STR(item, "type", strval(it, "kind"));
        BOOL(item, "movable", app_entry(slot));
        ADD(items, item);
    }
    DROP(raw);
    J *out = success("payload/list"), *available = ARR();
    for (size_t i = 0; i < COUNT(catalog); ++i) {
        J *meta = OBJ();
        STR(meta, "module", catalog[i].name);
        STR(meta, "result", catalog[i].unit);
        ADD(available, meta);
    }
    for (size_t i = 0; i < local_count; i++) {
        J *meta = OBJ();
        STR(meta, "module", local_apps[i].name);
        STR(meta, "filename", local_apps[i].file);
        STR(meta, "sha256", local_apps[i].hash);
        STR(meta, "source", "approved");
        ADD(available, meta);
    }
    PUT(out, "catalog", available);
    PUT(out, "installed", items);
    PUT(out, "order", order_array(order));
    BOOL(out, "enabled", order->enabled);
    return out;
}

/* 只接受目录、文件名及完整摘要均与主机登记匹配的单文件应用。 */
static int module_state(const Module *m) {
    char slot[96], dir[256], file[96], path[384];
    if (!path_format(slot, sizeof(slot), "local/%s", m->name) ||
        !path_format(dir, sizeof(dir), SLOT_DIR "/%s", m->name) ||
        !path_format(file, sizeof(file), "%s", m->file) ||
        !path_format(path, sizeof(path), "%s/%s", dir, file))
        return -1;
    J *raw = pm_get("/list_payloads");
    if (!ARRAY(ITEM(raw, "items"))) {
        DROP(raw);
        return -1;
    }
    int count = 0;
    J *it;
    EACH (it, ITEM(raw, "items")) {
        if (strcasecmp(strval(it, "slot"), slot))
            continue;
        if (!IS(strval(it, "slot"), slot) || !IS(strval(it, "kind"), "local") ||
            !IS(strval(it, "filename"), file) || !IS(strval(it, "path"), path)) {
            DROP(raw);
            return -1;
        }
        ++count;
    }
    DROP(raw);
    struct stat st;
    if (!count)
        return lstat(dir, &st) && errno == ENOENT ? 0 : -1;
    if (count != 1 || !safe_dir(dir))
        return -1;
    char actual[65];
    return file_digest(path, actual, NULL) && IS(actual, m->sha) ? 1 : -1;
}
static bool own_folder(const Module *m) {
    char dir[256], file[96];
    if (!path_format(dir, sizeof(dir), SLOT_DIR "/%s", m->name) ||
        !path_format(file, sizeof(file), "%s", m->file) || !safe_dir(dir))
        return false;
    DIR *d = opendir(dir);
    if (!d)
        return false;
    struct dirent *e;
    bool ok = true;
    for (;;) {
        errno = 0;
        e = readdir(d);
        if (!e) {
            if (errno)
                ok = false;
            break;
        }
        const char *name = e->d_name;
        if (IS(name, ".") || IS(name, ".."))
            continue;
        char path[448];
        if (!(IS(name, file) || IS(name, "meta.json")) ||
            !path_format(path, sizeof(path), "%s/%s", dir, name) || !regular_file(path, NULL)) {
            ok = false;
            break;
        }
    }
    closedir(d);
    return ok;
}
static unsigned char *bundled(const Module *m, size_t *len) {
    char path[256];
    off_t size;
    if (!path_format(path, sizeof(path), STATE "/%s/%s", m->unit ? "addons" : "files", m->file) ||
        !safe_dir(m->unit ? STATE "/addons" : STATE "/files") || !regular_file(path, &size) || size < 4 ||
        size > 1024 * 1024)
        return NULL;
    int fd = open(path, O_NOFOLLOW | O_RDONLY);
    if (fd < 0)
        return NULL;
    char hash[65];
    unsigned char *buf = malloc((size_t)size);
    ssize_t n = buf ? read(fd, buf, (size_t)size) : -1;
    close(fd);
    if (n != size) {
        free(buf);
        return NULL;
    }
    digest(buf, (size_t)n, hash);
    if (!IS(hash, m->sha)) {
        free(buf);
        return NULL;
    }
    *len = (size_t)n;
    return buf;
}
static J *install_module(const Module *m, const char *slot, bool remove, const Order *order) {
    int state = module_state(m);
    if (state < 0)
        return error_msg("conflict", "同名应用与本版摘要不符或管理器状态不明");
    if (state == (int)!remove)
        return success("unchanged");
    if (remove && (index_of(order, slot) >= 0 || !own_folder(m)))
        return error_msg("protected", "仍在自启动列表中，或应用目录含额外文件");
    size_t n = 0;
    unsigned char *data = remove ? NULL : bundled(m, &n);
    if (!remove && !data)
        return error_msg("catalog", "缺少已登记的本地文件或摘要不匹配");
    Order current;
    if (!fetch_order(&current) || !equal_order(order, &current) || module_state(m) != state ||
        (remove && !own_folder(m))) {
        free(data);
        return error_msg("conflict", "应用目录或启动设置变化");
    }
    char route[256];
    if (remove)
        snprintf(route, sizeof(route), "/manage:delete?slot=local%%2F%s", m->name);
    else {
        snprintf(route, sizeof(route), "/manage:check?filename=%s", m->file);
        J *check = pm_get(route);
        bool free_slot = IS(strval(check, "key"), m->name) && cJSON_IsFalse(ITEM(check, "file_exists")) &&
                         cJSON_IsFalse(ITEM(check, "folder_exists")) && cJSON_IsNull(ITEM(check, "existing"));
        DROP(check);
        if (!free_slot) {
            free(data);
            return error_msg("conflict", "管理器中已有同名记录，未覆盖");
        }
        snprintf(route, sizeof(route), "/manage:upload?filename=%s&mode=new", m->file);
    }
    HttpReply reply = service(true, true, route, data, n, "application/octet-stream");
    free(reply.data);
    free(data);
    if (module_state(m) != (int)!remove)
        return unconfirmed("管理器中的应用状态未确认，请先重新列出应用");
    J *out = success(remove ? "payload/uninstall" : "payload/install");
    STR(out, "module", m->name);
    BOOL(out, "verified", true);
    return out;
}
static J *launch_tool(const Module *m) {
    if (module_state(m) != 1)
        return error_msg("conflict", "请先安装对应版本的本地工具");
    J *out = NULL;
    char token[33], request[256], receipt[256], route[256];
    snprintf(request, sizeof(request), STATE "/%s.request", m->name);
    snprintf(receipt, sizeof(receipt), STATE "/%s.json", m->name);
    snprintf(route, sizeof(route), "/loadpayload:local/%s", m->name);
    if (!m->unit) {
        if (module_state(m) != 1)
            return error_msg("conflict", "本地应用身份已变化");
        HttpReply ack = service(true, true, route, NULL, 0, "application/json");
        bool accepted = ack.status == 200 && ack.data && (IS(ack.data, "OK") || IS(ack.data, "OK\n"));
        free(ack.data);
        if (!accepted)
            return unconfirmed("管理器未明确确认请求，请先核对应用状态");
        out = success("payload/launch");
        STR(out, "module", m->name);
        BOOL(out, "accepted", true);
        BOOL(out, "verified", false);
        return out;
    }
    if (module_state(m) != 1 || !random_hex(token) || !store_new(request, token, 32))
        return error_msg("conflict", "存在未完成的工具请求或本地版本已变更");
    HttpReply reply = service(true, true, route, NULL, 0, "application/json");
    free(reply.data);
    for (int i = 0; i < 40; ++i) {
        usleep(100000);
        J *ack = read_json(receipt);
        if (ack && IS(strval(ack, "nonce"), token) && cJSON_IsNumber(ITEM(ack, "value"))) {
            out = success("payload/launch");
            STR(out, "module", m->name);
            BOOL(out, "verified", true);
            NUM(out, m->unit, ITEM(ack, "value")->valuedouble);
            DROP(ack);
            unlink(receipt);
            return out;
        }
        DROP(ack);
    }
    char residual[40];
    if (read_small(request, residual, sizeof(residual)) == 32 && IS(token, residual))
        unlink(request);
    return unconfirmed("没有取得本轮应用回执，请勿重复启动");
}

static J *order_edit(Request *r, const Order *old) {
    const char *name = strval(r->body, "module");
    bool after = ITEM(r->body, "after") != NULL;
    const char *other = strval(r->body, after ? "after" : "before");
    char slot[136], before[136];
    if (!path_format(slot, sizeof(slot), "local/%s", name) ||
        !path_format(before, sizeof(before), "local/%s", other) || !app_entry(slot))
        return error_msg("input", "只支持调整普通应用");
    Order next = *old;
    int index = index_of(old, slot);
    const Module *m = lookup(name);
    if (IS(r->path, API "payload/move") ||
        (IS(r->path, API "payload/enable") && m && index >= 0 && (after || ITEM(r->body, "before")))) {
        bool absolute = ITEM(r->body, "position") != NULL;
        if (absolute + after + (ITEM(r->body, "before") != NULL) != 1)
            return error_msg("input", "请选择一种排序方式");
        int dest = index_of(old, before);
        if (absolute) {
            int pos = integer(r->body, "position", 0);
            if (pos < 1 || (unsigned)pos > old->count || index < 0)
                return error_msg("input", "位置超出启动列表");
            dest = pos - 1;
            if (dest == index)
                return success("unchanged");
            strcpy(before, old->rows[dest]);
            after = dest > index;
        }
        if (!app_entry(before) || index < 0 || dest < 0 || index == dest)
            return error_msg("input", "请选择两个已有的普通启动项");
        for (int i = index < dest ? index : dest; i <= (index > dest ? index : dest); ++i) {
            if (!app_entry(old->rows[i]))
                return error_msg("protected", "保留现有系统项和延时项的相对位置");
        }
        if (index < dest)
            --dest;
        if (after)
            ++dest;
        if (dest > index)
            memmove(next.rows[index], next.rows[index + 1], (size_t)(dest - index) * MAX_SLOT);
        else if (dest < index)
            memmove(next.rows[dest + 1], next.rows[dest], (size_t)(index - dest) * MAX_SLOT);
        memcpy(next.rows[dest], old->rows[index], MAX_SLOT);
    } else {
        if (!m)
            return error_msg("protected", "仅可增减已登记且核验通过的普通应用");
        if (IS(r->path, API "payload/enable")) {
            if (index >= 0)
                return success("unchanged");
            if (next.count >= MAX_ITEMS || module_state(m) != 1)
                return error_msg("conflict", "请先安装工具并检查列表容量");
            unsigned insert = next.count;
            if (ITEM(r->body, "before") || after) {
                int anchor = index_of(old, before);
                if ((after && ITEM(r->body, "before")) || anchor < 0 || !app_entry(before))
                    return error_msg("input", "相邻位置必须是已有的普通应用");
                insert = (unsigned)anchor + (after ? 1u : 0u);
                if (insert > 0 && next.rows[insert - 1][0] == '!')
                    return error_msg("protected", "不能拆开延时项与对应应用");
            }
            if (insert < next.count)
                memmove(next.rows[insert + 1], next.rows[insert], (next.count - insert) * MAX_SLOT);
            ++next.count;
            memcpy(next.rows[insert], slot, strlen(slot) + 1);
        } else if (IS(r->path, API "payload/disable")) {
            if (index < 0)
                return success("unchanged");
            --next.count;
            if ((unsigned)index < next.count)
                memmove(next.rows[index], next.rows[index + 1], (next.count - (unsigned)index) * MAX_SLOT);
        } else
            return error_msg("route", "未知的启动项操作");
    }
    if (equal_order(&next, old))
        return success("unchanged");
    char text[1024];
    if (!join_order(&next, text))
        return error_msg("limit", "启动列表过长");
    J *out = NULL;
    if (m && module_state(m) != 1)
        return error_msg("conflict", "应用与登记内容不一致");
    Order fresh;
    if (!fetch_order(&fresh) || !equal_order(old, &fresh) || (m && module_state(m) != 1))
        return error_msg("conflict", "启动设置已被修改");
    if (!make_directory(STATE "/orders"))
        return error_msg("io", "无法保存顺序备份");
    char id[33], file[256];
    if (!random_hex(id) || !path_format(file, sizeof(file), STATE "/orders/%s.json", id))
        return error_msg("io", "无法建立顺序备份");
    J *backup = OBJ();
    BOOL(backup, "enabled", old->enabled);
    PUT(backup, "before", order_array(old));
    PUT(backup, "after", order_array(&next));
    bool ok = store_json(file, backup);
    DROP(backup);
    if (!ok)
        return error_msg("io", "保存原顺序失败，未写入");
    J *cfg = OBJ();
    STR(cfg, "AUTOLOAD_LIST", text);
    BOOL(cfg, "AUTOLOAD_ENABLED", old->enabled);
    char *raw = cJSON_PrintUnformatted(cfg);
    DROP(cfg);
    if (!raw)
        return error_msg("memory", "无法提交顺序");
    HttpReply reply = service(true, true, "/set_config", raw, strlen(raw), "application/json");
    free(reply.data);
    free(raw);
    if (!fetch_order(&fresh) || !equal_order(&fresh, &next))
        out = unconfirmed("未能回读相同的启动顺序，请核对管理器");
    else {
        out = success("payload/order");
        PUT(out, "order", order_array(&fresh));
        BOOL(out, "verified", true);
        BOOL(out, "enabled", fresh.enabled);
    }
    STR(out, "backup", id);
    return out;
}

J *payload_api(Request *r) {
    Order order;
    bool valid = read_local_apps();
    if (!pm_ready() || !fetch_order(&order))
        return error_msg("manager", "需要已验证的 Payload Manager 0.6.6 和可读取的应用列表");
    if (IS(r->path, API "payload/list")) {
        J *out = payload_list(&order);
        BOOL(out, "catalog_valid", valid);
        return out;
    }
    if (!valid)
        return error_msg("catalog", "主机本地普通应用清单格式错误");
    if (IS(r->path, API "payload/enable") || IS(r->path, API "payload/disable") ||
        IS(r->path, API "payload/move"))
        return order_edit(r, &order);
    const Module *m = lookup(strval(r->body, "module"));
    if (!m)
        return error_msg("catalog", "模块未登记为普通应用");
    char slot[128];
    snprintf(slot, sizeof(slot), "local/%s", m->name);
    if (IS(r->path, API "payload/install"))
        return install_module(m, slot, false, &order);
    if (IS(r->path, API "payload/uninstall")) {
        if (index_of(&order, slot) < 0)
            return install_module(m, slot, true, &order);
        if (module_state(m) != 1 || !own_folder(m))
            return error_msg("protected", "应用目录或摘要不匹配，未改动自启动");
        Request disable = *r;
        disable.path = API "payload/disable";
        J *edit = order_edit(&disable, &order);
        if (!TRUEVAL(ITEM(edit, "verified")))
            return edit;
        Order current;
        J *out = fetch_order(&current) && index_of(&current, slot) < 0
                     ? install_module(m, slot, true, &current)
                     : unconfirmed("移除自启动后列表状态变化，未继续卸载");
        BOOL(out, "autostart_removed", true);
        STR(out, "order_backup", strval(edit, "backup"));
        DROP(edit);
        return out;
    }
    if (IS(r->path, API "payload/launch"))
        return launch_tool(m);
    return error_msg("route", "未知应用操作");
}
