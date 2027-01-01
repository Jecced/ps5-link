#include "pslink.h"

/* 本机保留按内容摘要归档的版本。一次仅操作一个标题的已存在目录。 */
#define BUILDS STATE "/builds"
#define PENDING BUILDS "/pending.json"
#define MAX_FILES 32

typedef struct {
    char sha[65];
    uint64_t bytes;
    mode_t mode;
} Image;
typedef struct {
    char relative[360], name[512], path[512];
    Image before, after;
} Entry;
typedef struct {
    Entry files[MAX_FILES];
    int count;
    char title[10], root[16], label[160];
} Group;

static bool token_ok(const char *s) {
    return strlen(s) == 32 && strspn(s, "0123456789abcdef") == 32;
}
static bool mode_ok(const char *s) {
    return strlen(s) == 4 && s[0] == '0' && strspn(s, "01234567") == 4;
}
bool build_pending(void) {
    struct stat st;
    return directory_state(BUILDS) < 0 || !lstat(PENDING, &st) || errno != ENOENT;
}
static bool idle(const Group *g) {
    Snapshot s;
    if (snapshot(&s))
        return false;
    if (!s.app)
        return true;
    if (!is_title(s.title) || IS(s.title, g->title))
        return false;
    for (int i = 0; i < g->count; i++)
        if (!strcasecmp(strrchr(g->files[i].name, '/') + 1, "eboot.bin"))
            return false;
    return true;
}
static bool same(const Image *a, const Image *b) {
    return IS(a->sha, b->sha) && a->mode == b->mode && a->bytes == b->bytes;
}
static bool current(const Entry *e, Image *v) {
    struct stat st, last;
    char path[512];
    memset(v, 0, sizeof(*v));
    if (!game_path(path, e->name, false) || !IS(path, e->path))
        return false;
    if (lstat(path, &st))
        return errno == ENOENT;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & 07000))
        return false;
    v->mode = st.st_mode & 0777;
    return file_digest(path, v->sha, &v->bytes) && !lstat(path, &last) && last.st_ino == st.st_ino &&
           last.st_dev == st.st_dev && last.st_mode == st.st_mode && last.st_size == st.st_size &&
           last.st_ctim.tv_sec == st.st_ctim.tv_sec && last.st_ctim.tv_nsec == st.st_ctim.tv_nsec;
}
static bool matches(const Entry *e, const Image *v) {
    Image live;
    return current(e, &live) && same(&live, v);
}
static bool get_image(const J *row, bool old, Image *v, mode_t fallback) {
    const char *sha = strval(row, old ? "before_sha256" : "sha256");
    const char *mode = strval(row, old ? "before_mode" : "mode");
    J *size = ITEM(row, old ? "before_bytes" : "bytes");
    if (!cJSON_IsNumber(size) || size->valuedouble < 0 || size->valuedouble > 274877906944. ||
        (double)(uint64_t)size->valuedouble != size->valuedouble ||
        !cJSON_IsString(ITEM(row, old ? "before_sha256" : "sha256")) ||
        !cJSON_IsString(ITEM(row, old ? "before_mode" : "mode")))
        return false;
    v->bytes = (uint64_t)size->valuedouble;
    if (!*sha)
        return !v->bytes && !*mode;
    if (!is_hash(sha) || (*mode && !mode_ok(mode)))
        return false;
    strcpy(v->sha, sha);
    v->mode = *mode ? (mode_t)strtoul(mode, NULL, 8) : fallback;
    return true;
}
static void put_image(J *row, bool old, const Image *v) {
    char mode[6] = "";
    if (*v->sha)
        snprintf(mode, sizeof(mode), "%04o", (unsigned)v->mode);
    STR(row, old ? "before_sha256" : "sha256", v->sha);
    STR(row, old ? "before_mode" : "mode", mode);
    NUM(row, old ? "before_bytes" : "bytes", (double)v->bytes);
}
static J *describe(const Group *g, const char *action) {
    J *out = success(action), *rows = ARR();
    STR(out, "title", g->title);
    STR(out, "root", g->root);
    STR(out, "label", g->label);
    int changes = 0;
    for (int i = 0; i < g->count; i++) {
        const Entry *e = g->files + i;
        J *row = OBJ();
        STR(row, "path", e->relative);
        put_image(row, true, &e->before);
        put_image(row, false, &e->after);
        if (!same(&e->before, &e->after))
            changes++;
        ADD(rows, row);
    }
    PUT(out, "files", rows);
    NUM(out, "changes", changes);
    return out;
}

enum Action { SWITCH, USE, ROLLBACK, VERIFY, RECOVER };
static J *prepare(Group *g, const J *doc, enum Action op) {
    const char *title = strval(doc, "title"), *label = strval(doc, "label"), *root = strval(doc, "root");
    J *rows = ITEM(doc, "files");
    int count = cJSON_GetArraySize(rows);
    if (!is_title(title) || !safe_component(label) || strlen(label) >= sizeof(g->label) ||
        !(IS(root, "homebrew") || IS(root, "games") || IS(root, "data")) || !ARRAY(rows) || count < 1 ||
        count > MAX_FILES)
        return error_msg("input", "无效标题、版本名、根目录或清单数量");
    strcpy(g->title, title);
    strcpy(g->label, label);
    strcpy(g->root, root);
    g->count = count;
    for (int i = 0; i < count; i++) {
        J *row = cJSON_GetArrayItem(rows, i);
        const char *rel = strval(row, "path");
        Entry *e = g->files + i;
        if (!unique_keys(row) || !*rel || strlen(rel) > 350 ||
            !path_format(e->name, sizeof(e->name), "/data/%s%s%s/%s", IS(root, "data") ? "" : root,
                         IS(root, "data") ? "" : "/", title, rel) ||
            !game_path(e->path, e->name, false))
            return error_msg("input", "目标必须是同一游戏内的普通文件，父目录必须已存在");
        strcpy(e->relative, rel);
        for (int j = 0; j < i; j++)
            if (!strcasecmp(g->files[j].relative, rel))
                return error_msg("input", "目标路径重复");
        Image live = {0}, old = {0}, next = {0};
        if (!current(e, &live))
            return error_msg("io", "无法读取和校验现有文件，未切换");
        if (!get_image(row, false, &next, *live.sha ? live.mode : 0600) || (op == SWITCH && !*next.sha) ||
            (op != SWITCH && !get_image(row, true, &old, 0600)))
            return error_msg("input", "文件长度、摘要或权限无效");
        if (op == ROLLBACK && !same(&live, &next))
            return error_msg("conflict", "当前文件已偏离该版本，未覆盖后续修改");
        if (op == RECOVER && !same(&live, &next) && !same(&live, &old))
            return unconfirmed("中断后的文件不属于原版本或目标版本，请保留现场核查");
        e->before = op == RECOVER ? old : live;
        e->after = op == ROLLBACK ? old : next;
        if ((*e->after.sha && !(e->after.mode & 0400)) || (*e->before.sha && !(e->before.mode & 0400)))
            return error_msg("input", "版本切换需要保留属主读权限以便核验和恢复");
        if (*e->after.sha && !e->after.bytes && !strcasecmp(strrchr(e->name, '/') + 1, "eboot.bin"))
            return error_msg("input", "主程序不能为空");
    }
    return NULL;
}
static bool blob_path(char path[512], const char *hash) {
    return is_hash(hash) && path_format(path, 512, BUILDS "/%s.blob", hash);
}
static bool valid_copy(const char *p, const Image *v) {
    char sha[65];
    uint64_t n = 0;
    return file_digest(p, sha, &n) && IS(sha, v->sha) && n == v->bytes;
}
static bool archive(const Image *v, const char *old_path) {
    if (!*v->sha)
        return true;
    char dest[512], staged[512];
    struct stat st;
    if (!blob_path(dest, v->sha))
        return false;
    if (!lstat(dest, &st))
        return valid_copy(dest, v);
    if (errno != ENOENT || !space_for(STATE, v->bytes))
        return false;
    if (!old_path) {
        if (!safe_dir(STATE "/files") ||
            !path_format(staged, sizeof(staged), STATE "/files/build-%s.bin", v->sha))
            return false;
        old_path = staged;
    }
    if (!copy_verify(old_path, dest, v->sha))
        return false;
    return valid_copy(dest, v);
}
static bool install(const Entry *e, const Image *from, const Image *to) {
    if (same(from, to))
        return matches(e, to);
    if (!*to->sha)
        return matches(e, from) && !unlink(e->path) && matches(e, to);
    char src[512], tmp[512], nonce[33];
    if (!blob_path(src, to->sha) || !random_hex(nonce) ||
        !path_format(tmp, sizeof(tmp), BUILDS "/.new-%s", nonce) || !space_for(STATE, to->bytes) ||
        !copy_verify(src, tmp, to->sha))
        return false;
    struct stat st;
    bool ok =
        !chmod(tmp, to->mode) && !lstat(tmp, &st) && (st.st_mode & 07777) == to->mode && matches(e, from);
    if (!ok || rename(tmp, e->path)) {
        unlink(tmp);
        return false;
    }
    return matches(e, to);
}
static bool verify_group(const Group *g, bool original) {
    for (int i = 0; i < g->count; i++) {
        const Entry *e = g->files + i;
        if (!matches(e, original ? &e->before : &e->after))
            return false;
    }
    return true;
}
static bool restore(const Group *g) {
    /* 只回退本次已发布的对象，不覆盖其他进程写入的内容。 */
    bool ok = true;
    for (int i = g->count - 1; i >= 0; i--) {
        const Entry *e = g->files + i;
        if (!idle(g))
            return false;
        if (matches(e, &e->before))
            continue;
        if (!matches(e, &e->after) || !install(e, &e->after, &e->before))
            ok = false;
    }
    return ok && verify_group(g, true) && !unlink(PENDING);
}

static J *commit_group(Group *g, const char *action) {
    char id[33], record[300], stage[300];
    if (!random_hex(id) || !make_directory(BUILDS) ||
        !path_format(record, sizeof(record), BUILDS "/%s.json", id) ||
        !path_format(stage, sizeof(stage), BUILDS "/.journal-%s", id))
        return error_msg("io", "无法建立版本目录");
    uint64_t largest = 0;
    for (int i = 0; i < g->count; i++) {
        Entry *e = g->files + i;
        if (!archive(&e->before, e->path) || !archive(&e->after, NULL))
            return error_msg("mismatch", "版本缓存、原件备份或空间核验失败，目标未改动");
        if (largest < e->after.bytes)
            largest = e->after.bytes;
        if (largest < e->before.bytes)
            largest = e->before.bytes;
    }
    if (!space_for(STATE, largest))
        return error_msg("space", "发布临时空间不足");
    if (!idle(g) || !verify_group(g, true) || build_pending())
        return error_msg("conflict", "游戏状态或原文件已变化，未发布");
    J *journal = describe(g, action);
    STR(journal, "snapshot", id);
    NUM(journal, "created", (double)time(NULL));
    bool ready = store_json(stage, journal);
    DROP(journal);
    if (!ready || rename(stage, PENDING)) {
        if (ready)
            unlink(stage);
        return error_msg("io", "无法写入恢复记录，目标未改动");
    }
    bool ok = true;
    for (int i = 0; i < g->count && ok; i++) {
        Entry *e = g->files + i;
        ok = idle(g) && install(e, &e->before, &e->after);
#ifdef PSL_TEST
        if (i == 0 && !access(STATE "/test-build-stop", F_OK))
            return unconfirmed("模拟进程中断");
        if (i == 0 && !access(STATE "/test-build-fail", F_OK))
            ok = false;
#endif
    }
    bool verified = ok && verify_group(g, false);
#ifdef PSL_TEST
    if (!access(STATE "/test-build-mismatch", F_OK))
        verified = false;
#endif
    if (!verified || rename(PENDING, record)) {
        bool rolled = restore(g);
        J *fail = rolled ? error_msg("mismatch", "发布或校验失败，已恢复整组原件并回读")
                         : unconfirmed("无法确认整组恢复，请检查 build list 和 build recover");
        BOOL(fail, "rolled_back", rolled);
        BOOL(fail, "build_pending", !rolled);
        return fail;
    }
    J *out = describe(g, action);
    STR(out, "snapshot", id);
    BOOL(out, "verified", true);
    return out;
}

static J *history(void) {
    int state = directory_state(BUILDS);
    if (state < 0)
        return error_msg("io", "版本目录不可用");
    DIR *d = state ? opendir(BUILDS) : NULL;
    if (state && !d)
        return error_msg("io", "版本目录不可读");
    J *result = success("build/list"), *rows = ARR();
    PUT(result, "snapshots", rows);
    BOOL(result, "pending", build_pending());
    if (!d)
        return result;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strlen(de->d_name) != 37 || !IS(de->d_name + 32, ".json") ||
            strspn(de->d_name, "0123456789abcdef") != 32)
            continue;
        char path[300];
        if (!path_format(path, sizeof(path), BUILDS "/%s", de->d_name))
            continue;
        J *doc = read_json(path);
        if (!doc || !token_ok(strval(doc, "snapshot")) || strncmp(de->d_name, strval(doc, "snapshot"), 32)) {
            DROP(doc);
            DROP(result);
            closedir(d);
            return error_msg("io", "版本记录损坏，无法提供完整列表");
        }
        J *row = OBJ();
        STR(row, "snapshot", strval(doc, "snapshot"));
        STR(row, "label", strval(doc, "label"));
        STR(row, "title", strval(doc, "title"));
        STR(row, "root", strval(doc, "root"));
        STR(row, "action", strval(doc, "action"));
        NUM(row, "created", integer(doc, "created", 0));
        NUM(row, "files", cJSON_GetArraySize(ITEM(doc, "files")));
        ADD(rows, row);
        DROP(doc);
    }
    closedir(d);
    return result;
}

static J *execute_build(Request *r, const J *doc, Group *g, enum Action op) {
    J *failure = prepare(g, doc, op);
    if (failure)
        return failure;
    const char *action = r->path + strlen(API);
    if (op == VERIFY) {
        J *out = describe(g, action);
        BOOL(out, "verified", integer(out, "changes", -1) == 0);
        STR(out, "snapshot", strval(doc, "snapshot"));
        return out;
    }
    if (!idle(g) || appearance_pending() || save_protection_active())
        return error_msg("busy", "请先退出目标游戏并完成待恢复操作");
    J *plan = describe(g, action), *reply = NULL;
    if (op != SWITCH)
        STR(plan, "source", strval(doc, "snapshot"));
    if (op != RECOVER && integer(plan, "changes", -1) == 0) {
        DROP(plan);
        reply = describe(g, "unchanged");
        BOOL(reply, "verified", true);
        return reply;
    }
    if (!authorized(r, plan, &reply))
        return reply;
    if (op == RECOVER) {
        if (!restore(g))
            return unconfirmed("尚未确认恢复，保留恢复记录");
        reply = success(action);
        BOOL(reply, "verified", true);
        BOOL(reply, "rolled_back", true);
        return reply;
    }
    return commit_group(g, action);
}

J *build_api(Request *r) {
    if (IS(r->path, API "build/list"))
        return history();
    if (IS(r->path, API "build/cached")) {
        char path[512], sha[65];
        const char *hash = strval(r->body, "sha256");
        if (!blob_path(path, hash) || directory_state(BUILDS) < 0)
            return error_msg("input", "无效缓存查询");
        J *out = success("build/cached");
        BOOL(out, "cached", file_digest(path, sha, NULL) && IS(sha, hash));
        return out;
    }
    enum Action op;
    if (IS(r->path, API "build/switch"))
        op = SWITCH;
    else if (IS(r->path, API "build/use"))
        op = USE;
    else if (IS(r->path, API "build/rollback"))
        op = ROLLBACK;
    else if (IS(r->path, API "build/verify"))
        op = VERIFY;
    else if (IS(r->path, API "build/recover"))
        op = RECOVER;
    else
        return error_msg("route", "未知版本操作");
    if (op != VERIFY && (op == RECOVER) != build_pending())
        return error_msg("conflict",
                         op == RECOVER ? "没有需要恢复的切换" : "存在未完成切换，请先执行 build recover");
    J *doc = r->body;
    if (op != SWITCH) {
        char path[300];
        const char *id = strval(r->body, "snapshot");
        if (op == RECOVER)
            strcpy(path, PENDING);
        else if (!token_ok(id) || !path_format(path, sizeof(path), BUILDS "/%s.json", id))
            return error_msg("input", "无效版本编号");
        doc = safe_dir(BUILDS) ? read_json(path) : NULL;
        if (!doc || !token_ok(strval(doc, "snapshot")) ||
            (op != RECOVER && !IS(strval(doc, "snapshot"), id))) {
            DROP(doc);
            return error_msg("missing", "找不到对应的完整版本记录");
        }
    }
    Group *g = calloc(1, sizeof(Group));
    J *out = g ? execute_build(r, doc, g, op) : error_msg("memory", "版本缓冲区不足");
    free(g);
    if (op != SWITCH)
        DROP(doc);
    return out;
}
