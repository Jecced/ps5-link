#include "pslink.h"

#define ART STATE "/appearance"
#define PENDING ART "/pending.json"
#define CAP 4
#define LIMIT (12u * 1024u * 1024u)
typedef struct {
    char path[384], before[65], after[65];
    int site;
    unsigned char *data;
    size_t len;
    mode_t mode;
    uid_t uid;
    gid_t gid;
} Change;
static const char *sites[CAP] = {"appmeta", "registration", "icon-cache", "homebrew"};
static const char *kinds[] = {"name", "icon", "cover", "splash"};

static unsigned le(const unsigned char *p) {
    return p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}
static unsigned be(const unsigned char *p) {
    return p[3] | ((unsigned)p[2] << 8) | ((unsigned)p[1] << 16) | ((unsigned)p[0] << 24);
}
static unsigned char *load_bytes(const char *path, size_t *n) {
    off_t len;
    if (!regular_file(path, &len) || len <= 0 || len > LIMIT)
        return NULL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return NULL;
    unsigned char *buf = malloc((size_t)len + 1);
    ssize_t got = buf ? read(fd, buf, (size_t)len) : -1;
    close(fd);
    if (got != len) {
        free(buf);
        return NULL;
    }
    buf[len] = 0;
    *n = (size_t)len;
    return buf;
}
static bool valid_image(const unsigned char *p, size_t n, bool ps5, int kind) {
    if (kind > 1 && ps5) {
        return n == 148 + 3840 * 2160 && !memcmp(p, "DDS ", 4) && le(p + 4) == 124 && le(p + 12) == 2160 &&
               le(p + 16) == 3840 && le(p + 28) <= 1 && le(p + 76) == 32 && !memcmp(p + 84, "DX10", 4) &&
               le(p + 128) == 98 && le(p + 132) == 3 && le(p + 136) == 0 && le(p + 140) == 1;
    }
    if (n < 57 || memcmp(p, "\x89PNG\r\n\x1a\n", 8) || be(p + 8) != 13 || memcmp(p + 12, "IHDR", 4) ||
        be(p + 16) != (kind == 1 ? 512u : 1920u) || be(p + 20) != (kind == 1 ? 512u : 1080u) || p[24] != 8 ||
        (p[25] != 2 && p[25] != 6) || p[26] || p[27] || p[28] > 1)
        return false;
    bool data = false;
    for (size_t i = 8; i + 12 <= n;) {
        size_t count = be(p + i);
        if (count > n - i - 12)
            return false;
        unsigned crc = ~0u;
        for (size_t k = i + 4; k < i + 8 + count; k++) {
            crc ^= p[k];
            for (int bit = 0; bit < 8; bit++)
                crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
        }
        if (~crc != be(p + i + 8 + count))
            return false;
        if (!memcmp(p + i + 4, "IDAT", 4) && count)
            data = true;
        if (!memcmp(p + i + 4, "IEND", 4))
            return data && count == 0 && i + 12 == n;
        i += count + 12;
    }
    return false;
}

static bool text_ok(const char *s) {
    if (!*s || strlen(s) > 128)
        return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 32 || *p == 127)
            return false;
    return true;
}
/* 读取 PS4 标题编号时与外观编辑共用同一套表项边界检查。 */
static bool sfo_fields(unsigned char *b, size_t n, char id[10], const char *want, unsigned char **selected) {
    if (n < 20 || memcmp(b, "\0PSF", 4))
        return false;
    size_t keys = le(b + 8), values = le(b + 12), count = le(b + 16);
    if (count > 512 || keys < 20 + 16 * count || values <= keys || values >= n)
        return false;
    bool matched = false;
    for (size_t i = 0; i < count; i++) {
        unsigned char *e = b + 20 + 16 * i;
        size_t off = keys + (le(e) & 65535), val = values + le(e + 12), size = le(e + 4), cap = le(e + 8);
        if (off >= values || !memchr(b + off, 0, values - off) || val > n || size > cap || cap > n - val)
            return false;
        const char *key = (char *)b + off;
        if (IS(key, "TITLE_ID")) {
            if (matched || size != 10 || b[val + 9] || !is_title((char *)b + val))
                return false;
            memcpy(id, b + val, 10);
            matched = true;
        }
        if (want && IS(key, want)) {
            if (*selected || (le(e) >> 16) != 0x204 || !size || b[val + size - 1])
                return false;
            *selected = e;
        }
    }
    return matched;
}
bool read_sfo_id(const char *path, char id[10]) {
    size_t n;
    unsigned char *b = load_bytes(path, &n);
    bool ok = b && sfo_fields(b, n, id, NULL, NULL);
    free(b);
    return ok;
}

/* 仅更新已存在的 PS4 字符串槽，保留原偏移、容量和其他元数据。 */
static bool sfo_title(unsigned char *b, size_t n, const char *title, const char *lang, const char *label) {
    const char *want = IS(lang, "default")   ? "TITLE"
                       : IS(lang, "zh-Hans") ? "TITLE_11"
                       : IS(lang, "zh-Hant") ? "TITLE_10"
                       : IS(lang, "en-US")   ? "TITLE_01"
                       : IS(lang, "ja-JP")   ? "TITLE_00"
                                             : NULL;
    if (!want)
        return false;
    unsigned char *entry = NULL;
    char id[10];
    if (!sfo_fields(b, n, id, want, &entry) || !IS(id, title) || !entry || le(entry + 8) < strlen(label) + 1)
        return false;
    size_t values = le(b + 12), count = le(b + 16);
    size_t len = strlen(label) + 1, at = values + le(entry + 12);
    for (size_t i = 0; i < count; i++) {
        unsigned char *e = b + 20 + 16 * i;
        size_t v = values + le(e + 12);
        if (e != entry && v < at + le(entry + 8) && at < v + le(e + 8))
            return false;
    }
    memset(b + at, 0, le(entry + 8));
    memcpy(b + at, label, len);
    for (int i = 0; i < 4; i++)
        entry[4 + i] = (unsigned char)(len >> (8 * i));
    return true;
}
static bool rename_data(Change *c, const char *title, const char *lang, const char *label) {
    if (title[0] == 'C') {
        c->data = load_bytes(c->path, &c->len);
        return c->data && sfo_title(c->data, c->len, title, lang, label);
    }
    J *meta = read_json(c->path), *loc = ITEM(meta, "localizedParameters");
    if (IS(lang, "default"))
        lang = strval(loc, "defaultLanguage");
    bool ok = IS(strval(meta, "titleId"), title) && unique_keys(loc) && strlen(lang) >= 2 &&
              strlen(lang) <= 16 && !IS(lang, "defaultLanguage") &&
              strspn(lang, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") == strlen(lang);
    if (ok) {
        J *row = ITEM(loc, lang);
        if (!row)
            row = cJSON_AddObjectToObject(loc, lang);
        if (!unique_keys(row))
            ok = false;
        else {
            cJSON_DeleteItemFromObjectCaseSensitive(row, "titleName");
            ok = STR(row, "titleName", label) != NULL;
        }
    }
    if (ok)
        c->data = (unsigned char *)cJSON_PrintUnformatted(meta);
    DROP(meta);
    if (!c->data)
        return false;
    c->len = strlen((char *)c->data);
    return c->len > 0 && c->len < 128 * 1024;
}

/* 不能通过请求传入路径。只处理本标题已存在的普通文件，绝不修改安装包。 */
static int locate(Change *c, const char *id, int kind, int site, bool folder) {
    const char *ps5[] = {"param.json", "icon0.png", "pic0.dds", "pic1.dds"};
    const char *ps4[] = {"param.sfo", "icon0.png", "pic0.png", "pic1.png"};
    const char *name = id[0] == 'P' ? ps5[kind] : ps4[kind];
    const char *bases[] = {USER "/appmeta", USER "/app", USER "/app", DATA "/homebrew"};
    if ((site == 2 && kind != 1) || (site == 3 && !folder))
        return 0;
    char dir[256], sub[300];
    int base_state = directory_state(bases[site]);
    if (base_state != 1)
        return base_state;
    if (!path_format(dir, sizeof(dir), "%s/%s", bases[site], id))
        return -1;
    int state = directory_state(dir);
    if (state != 1)
        return state;
    snprintf(sub, sizeof(sub), "%s%s", dir, site == 1 || site == 3 ? "/sce_sys" : "");
    state = directory_state(sub);
    if (state != 1)
        return state;
    if (!path_format(c->path, sizeof(c->path), "%s/%s", sub, name))
        return -1;
    struct stat st;
    if (lstat(c->path, &st))
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size <= 0 || st.st_size > LIMIT ||
        !file_digest(c->path, c->before, NULL))
        return -1;
    c->site = site;
    c->mode = st.st_mode & 0777;
    c->uid = st.st_uid;
    c->gid = st.st_gid;
    return 1;
}

static J *library_row(const char *id) {
    J *raw = sm_post("/api/v1/games", OBJ()), *list = ITEM(raw, "games"), *it, *one = NULL;
    int count = 0;
    if (ARRAY(list) && integer(raw, "count", -1) == cJSON_GetArraySize(list)) {
        EACH (it, list)
            if (IS(strval(it, "title_id"), id) && TRUEVAL(ITEM(it, "installed"))) {
                count++;
                one = it;
            }
    }
    J *out = count == 1 ? cJSON_Duplicate(one, true) : NULL;
    DROP(raw);
    return out;
}
static bool snapshot_id(const char *s) {
    return strlen(s) == 32 && strspn(s, "0123456789abcdef") == 32;
}
static J *manifest(const char *id) {
    char path[256];
    if (!snapshot_id(id) || !safe_dir(ART) || !path_format(path, sizeof(path), ART "/%s", id) ||
        !safe_dir(path))
        return NULL;
    snprintf(path, sizeof(path), ART "/%s/manifest.json", id);
    return read_json(path);
}
bool appearance_pending(void) {
    struct stat st;
    return directory_state(ART) < 0 || lstat(PENDING, &st) == 0 || errno != ENOENT;
}
static J *backups(const char *title) {
    J *out = success("appearance/backups"), *rows = ARR();
    PUT(out, "backups", rows);
    if (directory_state(ART) < 0) {
        DROP(out);
        return error_msg("conflict", "外观备份目录不可用");
    }
    if (appearance_pending()) {
        J *pending = read_json(PENDING);
        STR(out, "pending", strval(pending, "snapshot"));
        STR(out, "pending_title", strval(pending, "title"));
        DROP(pending);
    }
    if (directory_state(ART) == 0)
        return out;
    DIR *dir = safe_dir(ART) ? opendir(ART) : NULL;
    if (!dir) {
        DROP(out);
        return error_msg("io", "无法读取外观备份");
    }
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (!snapshot_id(e->d_name))
            continue;
        J *m = manifest(e->d_name);
        if (m && IS(strval(m, "title"), title)) {
            J *row = OBJ();
            STR(row, "snapshot", e->d_name);
            STR(row, "kind", strval(m, "kind"));
            NUM(row, "created", integer(m, "created", 0));
            ADD(rows, row);
        }
        DROP(m);
    }
    closedir(dir);
    return out;
}

static bool current(const Change *c, const char *hash) {
    char got[65];
    return file_digest(c->path, got, NULL) && IS(got, hash);
}
static bool replace_one(Change *c, const unsigned char *data, size_t n, const char *from, const char *to) {
    char tmp[460], tag[33], got[65];
    if (!random_hex(tag) || !path_format(tmp, sizeof(tmp), "%s.pslink-%s", c->path, tag) ||
        !store_new(tmp, data, n))
        return false;
    struct stat st;
    bool ok = !lstat(tmp, &st);
    if (ok && (st.st_uid != c->uid || st.st_gid != c->gid))
        ok = !chown(tmp, c->uid, c->gid);
    if (!ok || chmod(tmp, c->mode) || !file_digest(tmp, got, NULL) || !IS(got, to) || !current(c, from) ||
        rename(tmp, c->path)) {
        unlink(tmp);
        return false;
    }
    return current(c, to);
}
static J *transaction(Change *cs, int count, J *record, const char *recovery) {
    char key[33], dir[256], file[320];
    bool recovering = recovery != NULL;
    if (!space_for(STATE, (uint64_t)(count + 1) * LIMIT))
        return error_msg("space", "无法确认备份所需空间");
    if (recovering)
        strcpy(key, recovery);
    else if (!random_hex(key))
        return error_msg("entropy", "无法创建备份编号");
    snprintf(dir, sizeof(dir), ART "/%s", key);
    if (!recovering) {
        if (!make_directory(ART) || mkdir(dir, 0700))
            return error_msg("io", "无法建立备份目录");
        for (int i = 0; i < count; i++) {
            snprintf(file, sizeof(file), "%s/%d.bin", dir, cs[i].site);
            if (!copy_verify(cs[i].path, file, cs[i].before))
                return error_msg("io", "备份校验失败，未修改游戏");
        }
        NUM(record, "created", (double)time(NULL));
        snprintf(file, sizeof(file), "%s/manifest.json", dir);
        if (!store_json(file, record))
            return error_msg("io", "无法写入备份清单");
        J *marker = OBJ();
        STR(marker, "snapshot", key);
        STR(marker, "title", strval(record, "title"));
        bool saved = store_json(PENDING, marker);
        DROP(marker);
        if (!saved)
            return error_msg("conflict", "不能建立外观恢复记录");
    }
    bool ok = true;
    for (int i = 0; i < count; i++) {
        Change *c = &cs[i];
        if (IS(c->before, c->after))
            continue;
#ifdef PSL_TEST
        if (i == 1 && access(STATE "/art-fail", F_OK) == 0) {
            ok = false;
            break;
        }
#endif
        if (!game_idle() || !replace_one(c, c->data, c->len, c->before, c->after)) {
            ok = false;
            break;
        }
    }
    for (int i = 0; i < count; i++)
        if (!current(&cs[i], cs[i].after))
            ok = false;
    bool reverted = false;
    if (!ok && !recovering && game_idle()) {
        reverted = true;
        for (int i = count - 1; i >= 0; i--) {
            Change *c = &cs[i];
            if (current(c, c->before))
                continue;
            snprintf(file, sizeof(file), "%s/%d.bin", dir, c->site);
            size_t n = 0;
            unsigned char *old = load_bytes(file, &n);
            if (!old || !replace_one(c, old, n, c->after, c->before))
                reverted = false;
            free(old);
        }
    }
    J *out;
    if (!(ok || reverted) || unlink(PENDING))
        out = unconfirmed("保留恢复记录，核对 appearance backups 后按记录还原");
    else if (reverted)
        out = error_msg("io", "写入失败，已回读确认恢复原文件");
    else {
        out = success(strval(record, "action"));
        BOOL(out, "verified", true);
        BOOL(out, "display_verified", false);
        BOOL(out, "refresh_required", true);
        NUM(out, "copies", count);
        STR(out, "kind", strval(record, "kind"));
    }
    STR(out, "backup", key);
    return out;
}

static J *change_art(Request *r, const J *game, Change *cs) {
    const char *id = strval(r->body, "title"), *key = strval(r->body, "snapshot");
    bool restore = IS(r->path, API "appearance/restore"), rename_op = IS(r->path, API "appearance/rename");
    bool image = IS(r->path, API "appearance/image"), folder = IS(strval(game, "source_type"), "folder");
    if (directory_state(ART) < 0)
        return error_msg("conflict", "外观备份目录不可用");
    if (!restore && !rename_op && !image)
        return error_msg("route", "未知外观操作");
    if (!game_idle() || save_protection_active() || !cJSON_IsFalse(ITEM(game, "mounted")))
        return error_msg("busy", "请先退出游戏，确认没有挂载或待处理的还原");
    bool recovering = appearance_pending();
    if (recovering) {
        J *pending = read_json(PENDING);
        bool match = restore && snapshot_id(key) && IS(strval(pending, "snapshot"), key) &&
                     IS(strval(pending, "title"), id);
        DROP(pending);
        if (!match)
            return error_msg("conflict", "请先核对并还原未完成的外观操作");
    }
    J *old = restore ? manifest(key) : NULL;
    const char *type = strval(game, "source_type"), *version = strval(game, "version");
    if (restore && (!old || !IS(strval(old, "title"), id) || !IS(strval(old, "type"), type) ||
                    !IS(strval(old, "version"), version) || !ARRAY(ITEM(old, "copies")))) {
        DROP(old);
        return error_msg("conflict", "外观备份与当前游戏版本或标题不符");
    }
    const char *kind = restore ? strval(old, "kind") : rename_op ? "name" : strval(r->body, "kind");
    const char *hash = strval(r->body, "sha256"), *lang = strval(r->body, "language"),
               *label = strval(r->body, "label");
    int k = -1;
    for (int i = 0; i < 4; i++)
        if (IS(kinds[i], kind))
            k = i;
    int bytes = integer(r->body, "bytes", 0);
    if (k < 0 || (image && (!k || !is_hash(hash) || bytes <= 0 || bytes > (int)LIMIT)) ||
        (rename_op && (!text_ok(label) || !*lang))) {
        DROP(old);
        return error_msg("input", "外观类型、图片摘要、语言或名称无效");
    }
    J *plan = success(r->path + sizeof(API) - 1), *rows = ARR(), *out = NULL;
    PUT(plan, "copies", rows);
    STR(plan, "title", id);
    STR(plan, "type", type);
    STR(plan, "version", version);
    STR(plan, "kind", kind);
    BOOL(plan, "refresh_required", true);
    if (rename_op) {
        STR(plan, "language", lang);
        STR(plan, "label", label);
    }
    if (image) {
        STR(plan, "sha256", hash);
        NUM(plan, "bytes", bytes);
    }
    if (restore) {
        STR(plan, "snapshot", key);
        BOOL(plan, "recovery", recovering);
    }
    int count = 0;
    bool changed = false;
    for (int i = 0; i < CAP; i++) {
        Change *c = &cs[count];
        int state = locate(c, id, k, i, folder);
        if (state < 0)
            goto conflict;
        if (!state)
            continue;
        if (restore) {
            J *entry = cJSON_GetArrayItem(ITEM(old, "copies"), count);
            const char *before = strval(entry, "before"), *after = strval(entry, "after");
            if (integer(entry, "site", -1) != i || !is_hash(before) || !is_hash(after) ||
                (!IS(c->before, after) && !(recovering && IS(c->before, before))))
                goto conflict;
            char file[256];
            snprintf(file, sizeof(file), ART "/%s/%d.bin", key, i);
            c->data = load_bytes(file, &c->len);
            if (!c->data)
                goto conflict;
            digest(c->data, c->len, c->after);
            if (!IS(c->after, before))
                goto conflict;
        } else if (rename_op) {
            if (!rename_data(c, id, lang, label))
                goto conflict;
            digest(c->data, c->len, c->after);
        } else
            strcpy(c->after, hash);
        J *row = OBJ();
        NUM(row, "site", i);
        STR(row, "role", sites[i]);
        STR(row, "before", c->before);
        STR(row, "after", c->after);
        ADD(rows, row);
        if (!IS(c->before, c->after))
            changed = true;
        count++;
    }
    if (!count || (restore && count != cJSON_GetArraySize(ITEM(old, "copies"))))
        goto conflict;
    if (!changed && !recovering) {
        out = success("unchanged");
        goto done;
    }
    if (image) {
        char path[256];
        snprintf(path, sizeof(path), STATE "/files/%s.psart", hash);
        if (!safe_dir(STATE "/files"))
            goto conflict;
        cs[0].data = load_bytes(path, &cs[0].len);
        if (!cs[0].data || cs[0].len != (size_t)bytes ||
            !valid_image(cs[0].data, cs[0].len, id[0] == 'P', k)) {
            out = error_msg("input", "图片格式、尺寸或暂存内容错误");
            goto done;
        }
        char actual[65];
        digest(cs[0].data, cs[0].len, actual);
        if (!IS(hash, actual))
            goto conflict;
        for (int i = 1; i < count; i++) {
            cs[i].data = cs[0].data;
            cs[i].len = cs[0].len;
        }
    }
    if (!game_idle() || save_protection_active())
        goto conflict;
    out = transaction(cs, count, plan, recovering ? key : NULL);
    goto done;
conflict:
    out = error_msg("conflict", "没有可安全修改的外观副本、格式不支持、备份损坏或目标已变化");
done:
    if (image)
        for (int i = 1; i < CAP; i++)
            cs[i].data = NULL;
    DROP(old);
    DROP(plan);
    return out;
}
J *appearance_api(Request *r) {
    const char *id = strval(r->body, "title");
    if (!is_title(id))
        return error_msg("input", "标题编号格式错误");
    if (IS(r->path, API "appearance/backups"))
        return backups(id);
    J *game = library_row(id);
    bool folder = IS(strval(game, "source_type"), "folder");
    if (!game || (!folder && !IS(strval(game, "source_type"), "pkg"))) {
        DROP(game);
        return error_msg("library", "无法确认唯一的已安装标题或来源");
    }
    Change cs[CAP] = {0};
    J *out;
    if (IS(r->path, API "appearance/inspect")) {
        out = success("appearance/inspect");
        STR(out, "title", id);
        STR(out, "name", strval(game, "title_name"));
        STR(out, "type", strval(game, "source_type"));
        BOOL(out, "pending", appearance_pending());
        BOOL(out, "mounted", TRUEVAL(ITEM(game, "mounted")));
        for (int k = 0; k < 4; k++) {
            J *available = ARR();
            PUT(out, kinds[k], available);
            for (int i = 0; i < CAP; i++) {
                int state = locate(&cs[0], id, k, i, folder);
                if (state == 0)
                    continue;
                J *row = OBJ();
                STR(row, "role", sites[i]);
                BOOL(row, "regular", state == 1);
                if (state == 1)
                    STR(row, "sha256", cs[0].before);
                if (k == 0 && state == 1 && id[0] == 'P') {
                    J *meta = read_json(cs[0].path), *loc = ITEM(meta, "localizedParameters"), *it;
                    bool ok = IS(strval(meta, "titleId"), id) && unique_keys(loc);
                    BOOL(row, "matches", ok);
                    if (ok) {
                        J *titles = OBJ();
                        EACH (it, loc) {
                            const char *title = strval(it, "titleName");
                            if (text_ok(title))
                                STR(titles, it->string, title);
                        }
                        PUT(row, "titles", titles);
                    }
                    DROP(meta);
                }
                ADD(available, row);
            }
        }
    } else
        out = change_art(r, game, cs);
    for (int i = 0; i < CAP; i++)
        free(cs[i].data);
    DROP(game);
    return out;
}
