#include "pslink.h"
#ifdef PSL_TEST
static Snapshot foreground = {.raw = -1};
int snapshot(Snapshot *s) {
    *s = foreground;
    return 0;
}
static int transition(const char *id, int app, bool closing) {
    if (closing) {
        if (app != foreground.app || !IS(id, foreground.title))
            return -21;
        foreground = (Snapshot){.raw = -1};
    } else {
        foreground.raw = foreground.app = 101;
        memcpy(foreground.title, id, 10);
    }
    return 0;
}
#else
/* 仅接受系统前台游戏的标题和实例。没有系统进程操作或强制终止回退。 */
typedef struct {
    uint32_t size;
    int32_t user;
    uint32_t options;
    uint32_t reserved;
    uint64_t report;
    uint32_t flags;
    uint32_t padding;
} LaunchContext;
_Static_assert(sizeof(LaunchContext) == 32, "应用启动上下文长度错误");
extern int sceUserServiceInitialize(const void *);
extern int sceUserServiceGetForegroundUser(int *);
extern int sceSystemServiceLaunchApp(const char *, const char **, const LaunchContext *);
extern int sceLncUtilGetAppIdOfRunningBigApp(void);
extern int sceLncUtilGetAppTitleId(unsigned, char *);
extern int sceLncUtilKillApp(unsigned);

int snapshot(Snapshot *s) {
    static bool initialized;
    if (!initialized) {
        (void)sceUserServiceInitialize(NULL);
        initialized = true;
    }
    memset(s, 0, sizeof(*s));
    s->raw = sceLncUtilGetAppIdOfRunningBigApp();
    if (s->raw == -1 || s->raw == 0)
        return 0;
    if (s->raw < 0)
        return -24;
    s->app = s->raw;
    char id[64] = {0};
    if (sceLncUtilGetAppTitleId((unsigned)s->app, id) != 0)
        return -24;
    id[sizeof(id) - 1] = 0;
    if (strlen(id) != 9 || strspn(id, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != 9)
        return -24;
    memcpy(s->title, id, 10);
    return 0;
}
static int transition(const char *title, int app, bool closing) {
    Snapshot now;
    if (snapshot(&now))
        return -24;
    if (closing) {
        if (app <= 0 || app != now.app || !IS(title, now.title))
            return -21;
        return sceLncUtilKillApp((unsigned)now.app);
    }
    if (now.app)
        return -21;
    LaunchContext context = {.size = sizeof(context)};
    if (sceUserServiceGetForegroundUser(&context.user) || context.user <= 0)
        return -22;
    const char *arguments[1] = {NULL};
    int rc = sceSystemServiceLaunchApp(title, arguments, &context);
    return rc < 0 ? rc : 0;
}
#endif

/* 大型应用实例描述游戏生命周期。焦点由系统单独报告，既不读取像素也不操作手柄。 */
#ifndef PSL_TEST
extern int sceSystemServiceGetAppFocusedAppStatus(void *, void *);
#endif
static int read_focus(char title[64]) {
    title[0] = 0;
#ifdef PSL_TEST
    char simulated[64];
    int n = read_small(STATE "/focus-test", simulated, sizeof(simulated));
    if (n > 0) {
        if (IS(simulated, "unknown"))
            return -1;
        if (n != 9)
            return -1;
        memcpy(title, simulated, 10);
        return 201;
    }
    if (!foreground.app) {
        strcpy(title, "NPXS40087");
        return 201;
    }
    strcpy(title, foreground.title);
    return foreground.app;
#else
    _Alignas(16) unsigned char status[4096] = {0}, extra[4096] = {0};
    if (sceSystemServiceGetAppFocusedAppStatus(status, extra) != 0)
        return -1;
    int32_t id;
    memcpy(&id, status, sizeof(id));
    if (id <= 0 || sceLncUtilGetAppTitleId((unsigned)id, title) != 0)
        return -1;
    title[63] = 0;
    if (strlen(title) != 9 || strspn(title, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ") != 9)
        return -1;
    return id;
#endif
}
static void add_focus(J *out, const Snapshot *game) {
    char first[64] = {0}, last[64] = {0};
    int focused = read_focus(first);
    Snapshot now = {0};
    bool stable = focused > 0 && !snapshot(&now) && now.app == game->app && IS(now.title, game->title) &&
                  read_focus(last) == focused && IS(first, last);
    if (!stable) {
        STR(out, "screen", "unknown");
        cJSON_AddNullToObject(out, "focused_title");
        cJSON_AddNullToObject(out, "home_screen");
        cJSON_AddNullToObject(out, "game_focused");
        return;
    }
    bool home = IS(first, "NPXS40087");
    bool playing = game->app > 0 && focused == game->app && IS(first, game->title);
    STR(out, "screen", home ? "home" : playing ? "game" : !strncmp(first, "NPXS", 4) ? "system" : "other");
    STR(out, "focused_title", first);
    BOOL(out, "home_screen", home);
    BOOL(out, "game_focused", playing);
}

bool game_idle(void) {
    Snapshot s;
    return snapshot(&s) == 0 && !s.app;
}

/* 比较实际运行实例的标题。切回主界面不会让后台游戏变成已退出。 */
bool title_idle(const char *target) {
    Snapshot s;
    if (snapshot(&s))
        return false;
    return !s.app || (is_title(target) && *s.title && !IS(s.title, target));
}

static J *status_json(const char *action, const Snapshot *s) {
    J *obj = success(action);
    STR(obj, "title", s->title);
    NUM(obj, "session", s->app);
    BOOL(obj, "running", s->app > 0);
    return obj;
}

static J *listing(const char *id) {
    J *res = sm_post("/api/v1/games", OBJ());
    J *items = ITEM(res, "games");
    if (!ARRAY(items) || integer(res, "count", -1) != cJSON_GetArraySize(items)) {
        DROP(res);
        return NULL;
    }
    J *out = ARR(), *g;
    EACH (g, items) {
        const char *title = strval(g, "title_id");
        if (!is_title(title) || !TRUEVAL(ITEM(g, "installed")) || (*id && !IS(id, title)))
            continue;
        J *it = OBJ();
        STR(it, "title", title);
        STR(it, "name", strval(g, "title_name"));
        STR(it, "version", strval(g, "version"));
        STR(it, "type", strval(g, "source_type"));
        BOOL(it, "mounted", TRUEVAL(ITEM(g, "mounted")));
        ADD(out, it);
    }
    DROP(res);
    return out;
}

J *game_api(Request *r) {
    const char *id = strval(r->body, "title");
    if (IS(r->path, API "game/list")) {
        if (*id && !is_title(id))
            return error_msg("input", "标题编号格式不正确");
        J *rows = listing(id);
        if (!rows)
            return error_msg("library", "无法取得完整的游戏列表");
        J *out = success("game/list");
        PUT(out, "games", rows);
        return out;
    }
    Snapshot before = {0};
    if (snapshot(&before))
        return unconfirmed("暂时无法确认前台应用");
    if (IS(r->path, API "game/status")) {
        J *out = status_json("game/status", &before);
        add_focus(out, &before);
        return out;
    }
    bool closing = IS(r->path, API "game/close");
    if (!closing && !IS(r->path, API "game/launch"))
        return error_msg("route", "未知的游戏操作");
    if (!is_title(id))
        return error_msg("input", "只支持 CUSA 或 PPSA 加五位数字");
    if (closing) {
        if (!before.app || !IS(id, before.title) ||
            (ITEM(r->body, "session") && integer(r->body, "session", -1) != before.app))
            return error_msg("conflict", "前台标题或实例不匹配，未执行关闭");
    } else if (before.app) {
        if (IS(before.title, id))
            return status_json("unchanged", &before);
        return error_msg("conflict", "另一个前台应用正在运行，未切换");
    }
    J *target = listing(id);
    if (!target || cJSON_GetArraySize(target) != 1) {
        bool available = target != NULL;
        DROP(target);
        return available ? error_msg("not_installed", "未找到唯一的已安装游戏")
                         : error_msg("library", "无法核实主机游戏列表，未执行操作");
    }
    DROP(target);
    Snapshot fresh;
    if (snapshot(&fresh) || fresh.app != before.app || (closing && !IS(fresh.title, id)))
        return error_msg("conflict", "运行实例已变化，未执行");
    int rc = transition(id, before.app, closing);
    if (rc) {
        J *err = error_msg("system", "应用服务未确认操作，先核实游戏状态");
        NUM(err, "result", rc);
        return err;
    }
    int stable = 0, previous = 0;
    for (int i = 0; i < 100; ++i) {
#ifndef PSL_TEST
        usleep(250000);
#endif
        Snapshot current;
        if (snapshot(&current)) {
            stable = 0;
            continue;
        }
        if (closing ? !current.app : current.app > 0 && IS(current.title, id)) {
            if (previous != current.app)
                stable = 0;
            previous = current.app;
            if (++stable >= (closing ? 4 : 8)) {
                J *out = status_json(closing ? "game/close" : "game/launch", &current);
                BOOL(out, "verified", true);
                if (closing) {
                    STR(out, "closed", id);
                    NUM(out, "previous_session", before.app);
                }
                return out;
            }
        } else {
            if (current.app && !IS(id, current.title))
                return unconfirmed("前台游戏发生变化，请勿重复提交");
            stable = 0;
        }
    }
    return unconfirmed("等待游戏状态变化超时，请先回查 game status");
}
