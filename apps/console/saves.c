#include "pslink.h"
#define BACKUPS STATE "/saves"
#define JOURNAL BACKUPS "/pending.json"
#define MAX_SAVE_FILES 128
#define NAME_CAP 161
#define MAX_SAVE_BYTES (4ULL * 1024 * 1024 * 1024)

typedef struct {
    char name[NAME_CAP];
    uint64_t size;
    char hash[65], tag[65];
} DataFile;

typedef struct {
    DataFile items[MAX_SAVE_FILES];
    size_t count;
    uint64_t total;
    char sum[65];
} FileSet;

typedef struct {
    char dir[512];
    char profile[13];
    char title[10];
} Target;

static bool hex_id(const char *id, size_t size) {
    return strlen(id) == size && strspn(id, "0123456789abcdefABCDEF") == size;
}
static int compare_names(const void *a, const void *b) {
    return strcmp(((const DataFile *)a)->name, ((const DataFile *)b)->name);
}
static bool scan(const char *folder, FileSet *set, bool compute) {
    if (!safe_dir(folder))
        return false;
    DIR *d = opendir(folder);
    if (!d)
        return false;
    memset(set, 0, sizeof(*set));
    struct dirent *entry;
    bool ok = true;
    for (;;) {
        errno = 0;
        entry = readdir(d);
        if (!entry) {
            if (errno)
                ok = false;
            break;
        }
        const char *name = entry->d_name;
        if (IS(name, ".") || IS(name, ".."))
            continue;
        if (!safe_component(name) || set->count >= MAX_SAVE_FILES) {
            ok = false;
            break;
        }
        char path[768];
        off_t size;
        if (!path_format(path, sizeof(path), "%s/%s", folder, name) || !regular_file(path, &size) ||
            (uint64_t)size > MAX_SAVE_BYTES - set->total) {
            ok = false;
            break;
        }
        DataFile *f = &set->items[set->count++];
        memcpy(f->name, name, strlen(name) + 1);
        struct stat st;
        if (lstat(path, &st)) {
            ok = false;
            break;
        }
        object_tag(&st, f->tag);
        f->size = (uint64_t)size;
        set->total += f->size;
    }
    closedir(d);
    if (!ok || !set->count)
        return false;
    qsort(set->items, set->count, sizeof(DataFile), compare_names);
    if (!compute)
        return true;
    J *rows = ARR();
    for (size_t i = 0; i < set->count; ++i) {
        DataFile *f = &set->items[i];
        char path[768];
        uint64_t size;
        if (!path_format(path, sizeof(path), "%s/%s", folder, f->name) ||
            !file_digest(path, f->hash, &size) || size != f->size) {
            DROP(rows);
            return false;
        }
        J *row = OBJ();
        STR(row, "name", f->name);
        NUM(row, "bytes", (double)f->size);
        STR(row, "sha256", f->hash);
        ADD(rows, row);
    }
    char *text = cJSON_PrintUnformatted(rows);
    DROP(rows);
    if (!text)
        return false;
    digest(text, strlen(text), set->sum);
    free(text);
    return true;
}

/* 账户目录只用于定位。API 只给出本机生成的档案标记，不回传用户名和原始文件。 */
static bool each_title(J *list, const char *home, const char *profile, const char *base, const char *id,
                       const char *filter, Target *dest, size_t *found, FileSet *set) {
    char parent[384];
    if (!path_format(parent, sizeof(parent), "%s/%s", home, base))
        return false;
    if (!safe_dir(parent))
        return true;
    DIR *d = opendir(parent);
    if (!d)
        return false;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *name = e->d_name;
        if (!is_title(name) || (*id && !IS(id, name)) || (*filter && !IS(filter, profile)))
            continue;
        if ((name[0] == 'C') != IS(base, "savedata"))
            continue;
        Target t = {0};
        if (!path_format(t.dir, sizeof(t.dir), "%s/%s", parent, name) || !scan(t.dir, set, false))
            continue;
        memcpy(t.profile, profile, 13);
        memcpy(t.title, name, 10);
        *dest = t;
        ++*found;
        if (list) {
            J *it = OBJ();
            STR(it, "title", t.title);
            STR(it, "profile", profile);
            NUM(it, "bytes", (double)set->total);
            NUM(it, "files", (double)set->count);
            ADD(list, it);
        }
    }
    closedir(d);
    return true;
}

static int enumerate_saves(const char *id, const char *filter, J *list, Target *dest) {
    if (!safe_dir(USER "/home"))
        return -1;
    DIR *d = opendir(USER "/home");
    if (!d)
        return -1;
    size_t count = 0;
    FileSet *set = calloc(1, sizeof(*set));
    bool ok = set != NULL;
    struct dirent *e;
    while (ok && (e = readdir(d))) {
        if (!hex_id(e->d_name, 8))
            continue;
        char home[256], profile[65];
        if (!path_format(home, sizeof(home), USER "/home/%s", e->d_name) || !safe_dir(home))
            continue;
        digest(e->d_name, 8, profile);
        profile[12] = 0;
        ok = each_title(list, home, profile, "savedata", id, filter, dest, &count, set) &&
             each_title(list, home, profile, "savedata_prospero", id, filter, dest, &count, set);
    }
    free(set);
    closedir(d);
    return ok ? (int)count : -1;
}

static bool backup_dir(char dst[512], const char *id) {
    return hex_id(id, 32) && path_format(dst, 512, BACKUPS "/%s", id);
}
static bool manifest_path(char dst[512], const char *id) {
    return hex_id(id, 32) && path_format(dst, 512, BACKUPS "/%s.json", id);
}
/* 内容摘要与清单摘要分别验证。避免清单中只有标题或档案变动时误选其他存档。 */
static bool manifest_digest(const J *m, char out[65]) {
    const J *bytes = ITEM(m, "bytes"), *created = ITEM(m, "created");
    int count = integer(m, "files", -1);
    if (count < 1 || count > MAX_SAVE_FILES || !cJSON_IsNumber(bytes) ||
        !(bytes->valuedouble >= 0 && bytes->valuedouble <= MAX_SAVE_BYTES) ||
        bytes->valuedouble != (double)(uint64_t)bytes->valuedouble || !cJSON_IsNumber(created) ||
        !(created->valuedouble >= 0 && created->valuedouble < 1e12) ||
        created->valuedouble != (double)(uint64_t)created->valuedouble)
        return false;
    char line[256];
    if (!path_format(line, sizeof(line), "ps5-link-2|%s|%s|%s|%s|%" PRIu64 "|%d|%" PRIu64,
                     strval(m, "snapshot"), strval(m, "title"), strval(m, "profile"), strval(m, "sha256"),
                     (uint64_t)bytes->valuedouble, count, (uint64_t)created->valuedouble))
        return false;
    digest(line, strlen(line), out);
    return true;
}

static J *manifest_info(const Target *t, const FileSet *f, const char *id) {
    J *m = OBJ();
    NUM(m, "format", 2);
    STR(m, "title", t->title);
    STR(m, "profile", t->profile);
    STR(m, "snapshot", id);
    STR(m, "sha256", f->sum);
    NUM(m, "bytes", (double)f->total);
    NUM(m, "files", (double)f->count);
    NUM(m, "created", (double)time(NULL));
    char hash[65];
    if (!manifest_digest(m, hash) || !STR(m, "manifest_sha256", hash)) {
        DROP(m);
        return NULL;
    }
    return m;
}

/* 遇到不可读的记录同样停止变更，以免把损坏的记录当成没有记录。 */
bool save_protection_active(void) {
    struct stat s;
    if (lstat(BACKUPS, &s))
        return errno != ENOENT;
    if (!S_ISDIR(s.st_mode))
        return true;
    return !lstat(JOURNAL, &s) || errno != ENOENT;
}

static bool valid_manifest(J *obj, const char *id) {
    if (!obj || cJSON_GetArraySize(obj) != 9 || integer(obj, "format", 0) != 2 || !hex_id(id, 32) ||
        !IS(strval(obj, "snapshot"), id) || !is_title(strval(obj, "title")) ||
        !hex_id(strval(obj, "profile"), 12) || !is_hash(strval(obj, "sha256")))
        return false;
    char expected[65];
    return manifest_digest(obj, expected) && IS(expected, strval(obj, "manifest_sha256"));
}

static J *read_manifest(const char *id) {
    char path[512];
    if (!manifest_path(path, id))
        return NULL;
    J *obj = read_json(path);
    if (!valid_manifest(obj, id)) {
        DROP(obj);
        return NULL;
    }
    return obj;
}

static J *read_protection(void) {
    J *saved = read_json(JOURNAL);
    const char *id = strval(saved, "snapshot");
    J *manifest = valid_manifest(saved, id) ? read_manifest(id) : NULL;
    bool ok = manifest && cJSON_Compare(saved, manifest, true);
    DROP(saved);
    if (!ok) {
        DROP(manifest);
        return NULL;
    }
    return manifest;
}

static J *backup_list(const char *title, const char *profile) {
    DIR *d = opendir(BACKUPS);
    if (!d)
        return error_msg("io", "无法读取备份列表");
    J *rows = ARR();
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strlen(e->d_name) != 37 || !IS(e->d_name + 32, ".json"))
            continue;
        char id[33] = {0};
        memcpy(id, e->d_name, 32);
        J *m = read_manifest(id);
        if (!m)
            continue;
        if ((*title && !IS(title, strval(m, "title"))) || (*profile && !IS(profile, strval(m, "profile")))) {
            DROP(m);
            continue;
        }
        ADD(rows, m);
    }
    closedir(d);
    J *out = success("save/backups");
    PUT(out, "backups", rows);
    return out;
}

/* 双读原件，重新校验副本。只有全部一致才发布清单。 */
static J *capture(const Target *t, const FileSet *original) {
    char id[33], dir[512], manifest[512];
    if (!space_for(BACKUPS, original->total) || !random_hex(id) || !backup_dir(dir, id) ||
        !manifest_path(manifest, id) || mkdir(dir, 0700))
        return NULL;
    size_t copied = 0;
    for (size_t i = 0; i < original->count; ++i) {
        char src[768], dst[768];
        const DataFile *f = &original->items[i];
        if (!path_format(src, sizeof(src), "%s/%s", t->dir, f->name) ||
            !path_format(dst, sizeof(dst), "%s/%s", dir, f->name) || !copy_verify(src, dst, f->hash))
            break;
        ++copied;
    }
    FileSet *check = calloc(1, sizeof(*check));
    bool ok = copied == original->count && check && scan(t->dir, check, true) &&
              IS(check->sum, original->sum) && scan(dir, check, true) && IS(check->sum, original->sum) &&
              game_idle();
    free(check);
    if (ok) {
        J *m = manifest_info(t, original, id);
        if (m && store_json(manifest, m)) {
            J *saved = read_manifest(id);
            if (saved && cJSON_Compare(m, saved, true)) {
                DROP(m);
                return saved;
            }
            DROP(saved);
            unlink(manifest);
        }
        DROP(m);
    }
    for (size_t i = 0; i < copied; ++i) {
        char file[768];
        if (path_format(file, sizeof(file), "%s/%s", dir, original->items[i].name))
            unlink(file);
    }
    rmdir(dir);
    return NULL;
}

static bool same_layout(const FileSet *a, const FileSet *b) {
    if (a->count != b->count)
        return false;
    for (size_t i = 0; i < a->count; ++i) {
        if (!IS(a->items[i].name, b->items[i].name) || a->items[i].size != b->items[i].size)
            return false;
    }
    return true;
}

/* 只对同一档案、同一标题、同一组文件和相同长度的内容进行原位还原。
   不创建用户档位，不导入其他用户的存档，不修改系统索引或解释文件内容。 */
static bool restore_image(const Target *target, const char *source, const FileSet *images, bool undo) {
    unsigned char *buf = malloc(128 * 1024);
    if (!buf)
        return false;
    bool ok = true;
    for (size_t i = 0; i < images->count && ok; ++i) {
        const DataFile *f = &images->items[i];
        char src[768], dst[768], hash[65];
        off_t size;
        if (!game_idle() || !path_format(src, sizeof(src), "%s/%s", source, f->name) ||
            !path_format(dst, sizeof(dst), "%s/%s", target->dir, f->name) || !regular_file(dst, &size) ||
            (uint64_t)size != f->size || !file_digest(src, hash, NULL) || !IS(hash, f->hash)) {
            ok = false;
            break;
        }
        int in = open(src, O_RDONLY | O_NOFOLLOW);
        int out = open(dst, O_WRONLY | O_NOFOLLOW);
        struct stat st;
        ok = in >= 0 && out >= 0 && !fstat(out, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
             st.st_size == size;
        uint64_t left = f->size;
        while (ok && left) {
            if ((f->size - left) % (4 * 1024 * 1024) == 0 && !game_idle()) {
                ok = false;
                break;
            }
            size_t n = left > 128 * 1024 ? 128 * 1024 : (size_t)left;
            ok = read(in, buf, n) == (ssize_t)n && write(out, buf, n) == (ssize_t)n;
            left -= n;
        }
        if (ok && fsync(out))
            ok = false;
        if (in >= 0)
            close(in);
        if (out >= 0 && close(out))
            ok = false;
        if (ok && (!file_digest(dst, hash, NULL) || !IS(hash, f->hash)))
            ok = false;
#ifdef PSL_TEST
        if (!undo && !i && access(STATE "/simulate-failure", F_OK) == 0)
            ok = false;
#else
        (void)undo;
#endif
    }
    free(buf);
    FileSet *after = calloc(1, sizeof(*after));
    ok = ok && after && scan(target->dir, after, true) && IS(after->sum, images->sum) && game_idle();
    free(after);
    return ok;
}

static J *restore(Request *r, const Target *t, const FileSet *live, const char *id, const char *from,
                  const FileSet *source, bool recovering) {
    if (!same_layout(live, source))
        return error_msg("layout", "存档布局与备份不同，不建立或删除档位");
    if (IS(live->sum, source->sum) && !recovering)
        return success("unchanged");
    J *plan = success(recovering ? "save/recover" : "save/restore"), *out = NULL;
    STR(plan, "title", t->title);
    STR(plan, "profile", t->profile);
    STR(plan, "snapshot", id);
    STR(plan, "current_sha256", live->sum);
    STR(plan, "restore_sha256", source->sum);
    NUM(plan, "bytes", (double)source->total);
    if (!authorized(r, plan, &out))
        return out;
    J *before = NULL;
    if (!recovering) {
        before = capture(t, live);
        if (!before)
            return error_msg("conflict", "无法创建并核对还原前的安全备份，未写入");
        if (!store_json(JOURNAL, before)) {
            DROP(before);
            return error_msg("io", "还原保护记录未能落盘，未写入");
        }
    }
    FileSet *check = calloc(1, sizeof(*check));
    bool ready = check && game_idle() && scan(t->dir, check, true) && IS(live->sum, check->sum);
    free(check);
    if (!ready) {
        if (!recovering)
            unlink(JOURNAL);
        DROP(before);
        return error_msg("conflict", "前台应用或存档有变动，未还原");
    }
    /* 首个写入前核对保护记录确实可回读且与本次目标一致。 */
    J *protection = read_protection();
    bool protected =
        protection && IS(strval(protection, "snapshot"), recovering ? id : strval(before, "snapshot")) &&
        IS(strval(protection, "title"), t->title) && IS(strval(protection, "profile"), t->profile) &&
        IS(strval(protection, "sha256"), recovering ? source->sum : live->sum);
    DROP(protection);
    if (!protected) {
        DROP(before);
        return error_msg("conflict", "还原保护记录不一致，已停止写入。请核对 save pending");
    }
    bool done = IS(live->sum, source->sum) || restore_image(t, from, source, recovering);
    bool rollback = false;
    if (!done && before) {
        char fallback[512];
        rollback = backup_dir(fallback, strval(before, "snapshot")) && restore_image(t, fallback, live, true);
    }
    if (done || rollback) {
        if (unlink(JOURNAL))
            out = unconfirmed("结果已校验，但保护记录仍在，请检查还原状态");
        else if (rollback)
            out = error_msg("rolled_back", "还原未完成，已回退并核实原始存档");
        else {
            out = success(recovering ? "save/recover" : "save/restore");
            BOOL(out, "verified", true);
            STR(out, "snapshot", id);
            STR(out, "sha256", source->sum);
        }
    } else
        out = unconfirmed("还原未完成，保留了保护记录和原始备份。请勿启动游戏，先检查 save pending");
    if (before) {
        STR(out, "safety_snapshot", strval(before, "snapshot"));
        DROP(before);
    }
    return out;
}

/* 每个来源只保留最近一次完整校验的快照。分段请求只接受清单序号。 */
typedef struct {
    uint32_t peer;
    time_t used;
    char id[33], manifest[65];
    size_t count;
    struct {
        char name[NAME_CAP], tag[65];
    } files[MAX_SAVE_FILES];
} SaveReader;
static SaveReader readers[4];

static J *open_export(Request *r, J *meta, const char *dir, FileSet *set) {
    SaveReader *slot = readers;
    for (size_t i = 0; i < COUNT(readers); i++) {
        if (readers[i].peer == r->peer) {
            slot = readers + i;
            break;
        }
        if (readers[i].used < slot->used)
            slot = readers + i;
    }
    slot->count = 0;
    J *out = success("save/export"), *items = ARR();
    PUT(out, "manifest", meta);
    PUT(out, "entries", items);
    for (size_t i = 0; i < set->count; i++) {
        DataFile *f = set->items + i;
        char path[768];
        struct stat st;
        if (!path_format(path, sizeof(path), "%s/%s", dir, f->name) || lstat(path, &st) ||
            !S_ISREG(st.st_mode) || st.st_nlink != 1 || (uint64_t)st.st_size != f->size) {
            DROP(out);
            return error_msg("stale", "快照已变化");
        }
        strcpy(slot->files[i].name, f->name);
        object_tag(&st, slot->files[i].tag);
        if (!IS(f->tag, slot->files[i].tag)) {
            DROP(out);
            return error_msg("stale", "快照在校验时发生变化");
        }
        J *row = OBJ();
        STR(row, "name", f->name);
        NUM(row, "bytes", (double)f->size);
        STR(row, "sha256", f->hash);
        ADD(items, row);
    }
    slot->peer = r->peer;
    slot->used = time(NULL);
    strcpy(slot->id, strval(meta, "snapshot"));
    strcpy(slot->manifest, strval(meta, "manifest_sha256"));
    slot->count = set->count;
    return out;
}
static J *read_export(Request *r) {
    const char *id = strval(r->body, "snapshot");
    int index = integer(r->body, "index", -1);
    time_t now = time(NULL);
    for (size_t i = 0; i < COUNT(readers); i++) {
        SaveReader *s = readers + i;
        if (!s->count || s->peer != r->peer || !IS(id, s->id) ||
            !IS(strval(r->body, "manifest_sha256"), s->manifest) || index < 0 || (size_t)index >= s->count ||
            now < s->used || now - s->used > 300)
            continue;
        char dir[512], path[768], tag[65];
        struct stat st;
        if (!backup_dir(dir, id) || !safe_dir(dir) ||
            !path_format(path, sizeof(path), "%s/%s", dir, s->files[index].name) || lstat(path, &st))
            break;
        object_tag(&st, tag);
        if (!IS(tag, s->files[index].tag))
            break;
        s->used = now;
        return get_chunk(r, path, false, s->files[index].tag);
    }
    return error_msg("stale", "快照导出已过期或内容变化，请重新校验");
}

static J *handle_snapshot(Request *r, const char *id, FileSet *set, FileSet *live, bool recovering) {
    char dir[512];
    J *meta = read_manifest(id);
    if (!meta || !backup_dir(dir, id)) {
        DROP(meta);
        return error_msg("snapshot", "未找到有效备份清单");
    }
    if (!scan(dir, set, true) || !IS(strval(meta, "sha256"), set->sum) ||
        integer(meta, "files", -1) != (int)set->count || !cJSON_IsNumber(ITEM(meta, "bytes")) ||
        ITEM(meta, "bytes")->valuedouble != (double)set->total) {
        DROP(meta);
        return error_msg("mismatch", "本地备份内容或清单发生变化，拒绝继续");
    }
    if (IS(r->path, API "save/export"))
        return open_export(r, meta, dir, set);
    if (IS(r->path, API "save/verify")) {
        J *out = success("save/verify");
        PUT(out, "manifest", meta);
        BOOL(out, "verified", true);
        return out;
    }
    Target target;
    int count = enumerate_saves(strval(meta, "title"), strval(meta, "profile"), NULL, &target);
    DROP(meta);
    if (count != 1 || !game_idle() || !scan(target.dir, live, true))
        return error_msg("conflict", "未找到同一档案和标题的唯一存档，或游戏仍在运行");
    return restore(r, &target, live, id, dir, set, recovering);
}

static J *operations(Request *r, FileSet *live, FileSet *stored) {
    const char *title = strval(r->body, "title"), *profile = strval(r->body, "profile");
    if ((*title && !is_title(title)) || (*profile && !hex_id(profile, 12)))
        return error_msg("input", "无效的标题或档案标记");
    Target target;
    if (IS(r->path, API "save/list")) {
        J *items = ARR();
        if (enumerate_saves(title, profile, items, &target) < 0) {
            DROP(items);
            return error_msg("io", "存档目录不可读");
        }
        J *out = success("save/list");
        PUT(out, "saves", items);
        return out;
    }
    int state = directory_state(BACKUPS);
    if (state < 0)
        return error_msg("io", "无法访问备份区");
    if (IS(r->path, API "save/backups")) {
        if (state)
            return backup_list(title, profile);
        J *out = success("save/backups");
        PUT(out, "backups", ARR());
        return out;
    }
    const char *id = strval(r->body, "snapshot");
    if (IS(r->path, API "save/get"))
        return read_export(r);
    if (IS(r->path, API "save/verify") || IS(r->path, API "save/export"))
        return handle_snapshot(r, id, stored, live, false);
    struct stat st;
    bool pending = !lstat(JOURNAL, &st);
    if (!pending && errno != ENOENT)
        return error_msg("io", "无法核实还原状态");
    if (IS(r->path, API "save/pending")) {
        J *out = success("save/pending");
        BOOL(out, "pending", pending);
        if (pending) {
            J *p = read_protection();
            if (p)
                PUT(out, "safety", p);
            else
                BOOL(out, "invalid_record", true);
        }
        return out;
    }
    if (IS(r->path, API "save/recover")) {
        J *p = pending ? read_protection() : NULL;
        bool valid = p && IS(id, strval(p, "snapshot")) && hex_id(id, 32);
        DROP(p);
        if (!valid)
            return error_msg("conflict", "请提供保护记录中的原始备份编号");
        return handle_snapshot(r, id, stored, live, true);
    }
    if (pending)
        return error_msg("conflict", "存在未完成还原，请先查看 save pending");
    if (IS(r->path, API "save/restore"))
        return handle_snapshot(r, id, stored, live, false);
    if (!IS(r->path, API "save/backup"))
        return error_msg("route", "未知存档操作");
    if (!is_title(title))
        return error_msg("input", "创建备份需要标题编号");
    if (!game_idle())
        return error_msg("busy", "备份前请先保存并退出游戏");
    if (enumerate_saves(title, profile, NULL, &target) != 1 || !scan(target.dir, live, true))
        return error_msg("conflict", "存档不存在、无法完整读取或存在多个档案，请核对存档列表");
    J *plan = success("save/backup"), *out = NULL;
    STR(plan, "title", title);
    STR(plan, "profile", target.profile);
    STR(plan, "sha256", live->sum);
    NUM(plan, "bytes", (double)live->total);
    if (!authorized(r, plan, &out))
        return out;
    if (!make_directory(BACKUPS))
        return error_msg("io", "无法建立备份区，未写入");
    J *meta = capture(&target, live);
    if (!meta)
        return error_msg("conflict", "备份期间内容变化或无法完整写入，未发布备份");
    out = success("save/backup");
    PUT(out, "manifest", meta);
    BOOL(out, "verified", true);
    return out;
}
J *save_api(Request *r) {
    FileSet *sets = calloc(2, sizeof(*sets));
    if (!sets)
        return error_msg("memory", "无法分配存档校验缓冲区");
    J *out = operations(r, &sets[0], &sets[1]);
    free(sets);
    return out;
}
