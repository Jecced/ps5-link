#include "pslink.h"
/* 包来源由主机本地清单固定。HTTP 请求只能传标题，不能传路径或改清单。 */
#define CATALOG STATE "/verified-games.json"

typedef struct {
    char path[512];
    const char *sha;
    uint64_t bytes;
    J *catalog;
} Package;

static bool package_for(const char *id, Package *pkg) {
    if (!is_title(id))
        return false;
    pkg->catalog = read_json(CATALOG);
    J *entries = ITEM(pkg->catalog, "verified"), *entry;
    if (!ARRAY(entries))
        return false;
    J *found = NULL;
    EACH (entry, entries) {
        if (!IS(strval(entry, "title_id"), id))
            continue;
        if (found)
            return false;
        found = entry;
    }
    J *artifact = ITEM(found, "artifact"), *size = ITEM(artifact, "bytes");
    const char *hash = strval(artifact, "sha256");
    if (!is_hash(hash) || !cJSON_IsNumber(size) || size->valuedouble < 128 ||
        size->valuedouble > 274877906944.0 || (double)(uint64_t)size->valuedouble != size->valuedouble)
        return false;
    pkg->bytes = (uint64_t)size->valuedouble;
    pkg->sha = hash;
    return path_format(pkg->path, sizeof(pkg->path), STATE "/files/%s.pkg", id);
}

static bool package_matches(const Package *p) {
    off_t n;
    if (!safe_dir(STATE "/files") || !regular_file(p->path, &n) || (uint64_t)n != p->bytes)
        return false;
    char actual[65];
    return file_digest(p->path, actual, NULL) && IS(actual, p->sha);
}

static J *job(int id) {
    J *request = OBJ();
    if (id > 0)
        NUM(request, "job_id", id);
    J *raw = sm_post("/api/v1/games/storage/status", request);
    if (!raw || !cJSON_IsBool(ITEM(raw, "active")) || (id > 0 && integer(raw, "job_id", -1) != id)) {
        DROP(raw);
        return NULL;
    }
    J *reply = success("package/status");
    STR(reply, "state", strval(raw, "state"));
    STR(reply, "title", strval(raw, "title_id"));
    NUM(reply, "job", integer(raw, "job_id", 0));
    BOOL(reply, "active", TRUEVAL(ITEM(raw, "active")));
    J *progress = ITEM(raw, "progress_percent");
    if (cJSON_IsNumber(progress) && progress->valuedouble >= 0 && progress->valuedouble <= 100)
        NUM(reply, "progress", progress->valuedouble);
    DROP(raw);
    return reply;
}

static bool storage_free(void) {
    J *current = job(0);
    bool ok = current && cJSON_IsFalse(ITEM(current, "active"));
    DROP(current);
    if (!ok)
        return false;
    J *args = OBJ();
    STR(args, "action", "status");
    J *queue = sm_post("/api/v1/packages/queue", args);
    ok = queue && cJSON_IsFalse(ITEM(queue, "queue_running")) && integer(queue, "queue_completed", -1) >= 0 &&
         integer(queue, "queue_completed", -1) == integer(queue, "queue_total", -2);
    DROP(queue);
    return ok;
}

/* 只认完整的库记录。服务失联与未安装必须分开处理。 */
static int installed(const char *id, J **result) {
    J *list = sm_post("/api/v1/games", OBJ());
    J *games = ITEM(list, "games"), *game;
    int count = 0;
    *result = NULL;
    if (!ARRAY(games) || integer(list, "count", -1) != cJSON_GetArraySize(games)) {
        DROP(list);
        return -1;
    }
    EACH (game, games) {
        if (!IS(strval(game, "title_id"), id) || !TRUEVAL(ITEM(game, "installed")))
            continue;
        if (++count == 1)
            *result = cJSON_Duplicate(game, true);
    }
    DROP(list);
    if (count == 0)
        return 0;
    if (count == 1 && *result)
        return 1;
    DROP(*result);
    *result = NULL;
    return -1;
}

static bool removable(J *game) {
    return game && IS(strval(game, "source_type"), "pkg") && TRUEVAL(ITEM(game, "can_uninstall")) &&
           cJSON_IsFalse(ITEM(game, "mounted"));
}

static J *install(Request *r, const char *id, Package *pkg) {
    if (!package_for(id, pkg))
        return error_msg("unverified", "主机本地没有该标题的实测包记录");
    if (!space_for(USER, pkg->bytes))
        return error_msg("space", "安装空间不足或无法核对剩余空间");
    if (!package_matches(pkg))
        return error_msg("mismatch", "安装包缺失，或长度与 SHA-256 不匹配");
    J *plan = success("package/install"), *out = NULL;
    STR(plan, "title", id);
    STR(plan, "sha256", pkg->sha);
    NUM(plan, "bytes", (double)pkg->bytes);
    if (!authorized(r, plan, &out))
        return out;
    J *record = NULL;
    int exists = installed(id, &record);
    DROP(record);
    if (exists != 0 || !storage_free() || !game_idle())
        return error_msg("conflict", "安装前状态已变更");
    J *args = OBJ();
    STR(args, "path", pkg->path);
    J *res = sm_post("/api/v1/packages/install", args);
    int number = integer(res, "job_id", -1);
    DROP(res);
    if (number <= 0)
        return unconfirmed("未收到任务编号，请通过安装状态和游戏列表核实");
    out = success("package/install");
    STR(out, "title", id);
    NUM(out, "job", number);
    BOOL(out, "accepted", true);
    BOOL(out, "verified", false);
    return out;
}

static J *uninstall(Request *r, const char *id, J *game) {
    if (!removable(game))
        return error_msg("protected", "只接受游戏库明确允许卸载的未挂载安装包，保留文件夹和镜像");
    J *plan = success("package/uninstall"), *out = NULL;
    STR(plan, "title", id);
    STR(plan, "name", strval(game, "title_name"));
    STR(plan, "version", strval(game, "version"));
    STR(plan, "content_id", strval(game, "content_id"));
    STR(plan, "warning", "将卸载该标题的应用及关联游戏内容。不会发出删除存档或安装源文件的请求");
    J *stamp = ITEM(game, "install_time");
    if (stamp)
        PUT(plan, "installed_at", cJSON_Duplicate(stamp, true));
    if (!authorized(r, plan, &out))
        return out;
    J *now = NULL;
    bool same = installed(id, &now) == 1 && removable(now) &&
                IS(strval(game, "content_id"), strval(now, "content_id")) &&
                IS(strval(game, "version"), strval(now, "version")) &&
                cJSON_Compare(ITEM(game, "install_time"), ITEM(now, "install_time"), true);
    DROP(now);
    if (!same || !storage_free() || !game_idle())
        return error_msg("conflict", "卸载前应用或任务状态变化");
    J *args = OBJ();
    STR(args, "title_id", id);
    J *res = sm_post("/api/v1/games/uninstall", args);
    bool accepted = res != NULL;
    DROP(res);
    int absent = 0;
    for (int i = 0; i < 20; ++i) {
        usleep(300000);
        J *check = NULL;
        int n = installed(id, &check);
        DROP(check);
        if (n == 0) {
            if (++absent >= 2) {
                out = success("package/uninstall");
                STR(out, "title", id);
                BOOL(out, "verified", true);
                return out;
            }
        } else
            absent = 0;
    }
    return unconfirmed(accepted ? "已受理卸载，尚未确认游戏已移除" : "未能确认卸载结果，先刷新游戏列表");
}

J *package_api(Request *r) {
    const char *title = strval(r->body, "title");
    if (IS(r->path, API "package/status")) {
        int n = integer(r->body, "job", 0);
        if (n < 0)
            return error_msg("input", "无效的任务编号");
        J *current = job(n);
        if (!current)
            return unconfirmed("未查到指定安装任务，先检查游戏列表");
        J *record = NULL;
        if (is_title(title) && installed(title, &record) == 1) {
            BOOL(current, "registered", true);
            BOOL(current, "verified",
                 n > 0 && IS(strval(current, "title"), title) && !TRUEVAL(ITEM(current, "active")) &&
                     (IS(strval(current, "state"), "completed") || IS(strval(current, "state"), "done") ||
                      IS(strval(current, "state"), "success")) &&
                     IS(strval(record, "source_type"), "pkg"));
        } else
            BOOL(current, "verified", false);
        DROP(record);
        return current;
    }
    bool remove = IS(r->path, API "package/uninstall");
    if (!remove && !IS(r->path, API "package/install"))
        return error_msg("route", "未知安装操作");
    if (!is_title(title))
        return error_msg("input", "无效的标题编号");
    if (!sm_ready(remove ? "uninstall_game" : "pkg_install"))
        return error_msg("library", "主机未声明相应的游戏管理能力");
    J *record = NULL;
    int known = installed(title, &record);
    if (known < 0)
        return error_msg("library", "未取得完整安装记录");
    if (known == (int)!remove) {
        DROP(record);
        J *out = success("unchanged");
        STR(out, "title", title);
        BOOL(out, "installed", known > 0);
        return out;
    }
    if (!game_idle() || !storage_free()) {
        DROP(record);
        return error_msg("busy", "请先结束前台游戏并等待存储任务完成");
    }
    Package pkg = {0};
    J *out = remove ? uninstall(r, title, record) : install(r, title, &pkg);
    DROP(record);
    DROP(pkg.catalog);
    return out;
}
