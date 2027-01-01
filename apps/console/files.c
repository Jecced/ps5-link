#include "pslink.h"
#define ROOT STATE "/files"
#define CHUNK 262144u
#define MAX_FILE (256ULL * 1024 * 1024 * 1024)

typedef struct {
    char token[33], expected[65], previous[65], name[512], stage[512];
    uint32_t peer;
    uint64_t size, offset;
    mode_t mode, previous_mode;
    bool explicit_mode, upsert, replace;
    time_t updated;
    struct stat parent;
} Upload;
static Upload transfer;

static bool amount(J *body, const char *key, uint64_t *value) {
    J *v = ITEM(body, key);
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= 0 && v->valuedouble <= (double)MAX_FILE) ||
        (double)(uint64_t)v->valuedouble != v->valuedouble)
        return false;
    *value = (uint64_t)v->valuedouble;
    return true;
}

/* 按实际目录逐层检查普通数据路径，不从目录名推断游戏编号。 */
static bool path_part(const char *s) {
    if (!*s || IS(s, ".") || IS(s, "..") || strlen(s) > 255 || strpbrk(s, "/\\"))
        return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 32 || *p == 127)
            return false;
    return true;
}
static bool game_program(const char *name) {
    return *name == '/' && !strcasecmp(strrchr(name, '/') + 1, "eboot.bin");
}
/* 只接受完整标题目录名。自定义目录可用主程序旁的游戏元数据识别。 */
static bool program_title(const char *name, const char *source, char id[10]) {
    const char *leaf = strrchr(name, '/');
    if (!leaf || strlen(name) >= 510)
        return false;
    id[0] = 0;
    for (const char *p = name + 1; p < leaf;) {
        const char *end = strchr(p, '/');
        if (end - p == 9) {
            char part[10] = {0};
            for (int i = 0; i < 9; i++)
                part[i] = (char)toupper((unsigned char)p[i]);
            if (is_title(part)) {
                if (*id && !IS(id, part))
                    return false;
                memcpy(id, part, sizeof(part));
            }
        }
        p = end + 1;
    }
    if (*id)
        return true;
    /* 整个目录移动时，随主程序迁移的元数据仍位于原目录。 */
    if (source) {
        name = source;
        leaf = strrchr(name, '/');
    }
    char meta[512], path[512];
    int len = (int)(leaf - name);
    if (path_format(meta, sizeof(meta), "%.*s/sce_sys/param.json", len, name) &&
        game_path(path, meta, false) && regular_file(path, NULL)) {
        J *doc = read_json(path);
        const char *title = strval(doc, "titleId");
        bool ok = is_title(title);
        if (ok)
            memcpy(id, title, 10);
        DROP(doc);
        return ok;
    }
    return path_format(meta, sizeof(meta), "%.*s/sce_sys/param.sfo", len, name) &&
           game_path(path, meta, false) && read_sfo_id(path, id);
}
static bool program_idle_at(const char *name, const char *source) {
    if (!game_program(name))
        return true;
    char id[10];
    return title_idle(program_title(name, source, id) ? id : NULL);
}
static bool program_idle(const char *name) {
    return program_idle_at(name, NULL);
}

/* 存储卷根可浏览。服务状态和管理器配置仍由各自接口维护。 */
static bool volume_root(const char *name) {
    if (IS(name, "/data"))
        return true;
    if (strncmp(name, "/mnt/usb", 8))
        return false;
    const char *number = name + 8;
    return *number && strspn(number, "0123456789") == strlen(number);
}
static bool container_dir(const char *name) {
    return volume_root(name) || IS(name, "/data/homebrew") || IS(name, "/data/games");
}
bool game_path(char out[512], const char *name, bool directory) {
    if (*name != '/' || strlen(name) >= 510)
        return false;
    char parts[512];
    strcpy(parts, name + 1);
    char *rest = parts;
#ifdef PSL_TEST
    strcpy(out, ".");
#else
    out[0] = 0;
#endif
    const char *part = strsep(&rest, "/");
    if (IS(part, "mnt")) {
        if (!rest)
            return false;
        strcat(out, "/mnt");
        if (!safe_dir(out))
            return false;
        part = strsep(&rest, "/");
        char mount[512];
        if (!path_format(mount, sizeof(mount), "/mnt/%s", part) || !volume_root(mount))
            return false;
    } else if (!IS(part, "data"))
        return false;
    strcat(out, "/");
    strcat(out, part);
    if (!safe_dir(out))
        return false;
    bool top = IS(part, "data");
    while (rest) {
        part = strsep(&rest, "/");
        if (!path_part(part) || (top && (!strcasecmp(part, "ps5-link") || !strcasecmp(part, "pldmgr"))))
            return false;
        top = false;
        strcat(out, "/");
        strcat(out, part);
        if (!rest && !directory) {
            struct stat st;
            if (lstat(out, &st))
                return errno == ENOENT;
            return S_ISREG(st.st_mode) && st.st_nlink == 1;
        }
        if (!safe_dir(out))
            return false;
    }
    return directory;
}
static bool path_for(char out[512], const char *name) {
    if (*name == '/')
        return game_path(out, name, false);
    return safe_component(name) && path_format(out, 512, ROOT "/%s", name);
}
/* 目录本身能 lstat 即可查看权限，无需先列目录。 */
static void mode_string(J *out, const char *key, mode_t mode) {
    char buf[6];
    snprintf(buf, sizeof(buf), "%04o", (unsigned)(mode & 07777));
    STR(out, key, buf);
}

static bool same_object(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           (a->st_mode & S_IFMT) == (b->st_mode & S_IFMT) && (S_ISDIR(b->st_mode) || b->st_nlink == 1);
}

static void perm_fields(J *out, const char *name, const struct stat *st) {
    STR(out, "name", name);
    STR(out, "kind", S_ISDIR(st->st_mode) ? "dir" : "file");
    mode_string(out, "mode", st->st_mode);
    if (S_ISREG(st->st_mode))
        NUM(out, "bytes", (double)st->st_size);
}

void object_tag(const struct stat *st, char tag[65]) {
    char raw[256];
    snprintf(raw, sizeof(raw), "%ju:%ju:%ju:%ju:%jd:%jd:%jd:%jd:%jd", (uintmax_t)st->st_dev,
             (uintmax_t)st->st_ino, (uintmax_t)st->st_mode, (uintmax_t)st->st_uid,
             (intmax_t)st->st_ctim.tv_sec, (intmax_t)st->st_ctim.tv_nsec, (intmax_t)st->st_mtim.tv_sec,
             (intmax_t)st->st_mtim.tv_nsec, (intmax_t)st->st_size);
    digest(raw, strlen(raw), tag);
}

/* 先完整枚举、排序并绑定对象清单。只持有一个目录句柄，避免深目录耗尽栈或描述符。 */
static int tree_order(const void *a, const void *b) {
    const TreeItem *left = a, *right = b;
    /* 删除和改权限按逆序执行，先处理主程序，避免提前移除或封闭 sce_sys。 */
    bool x = S_ISREG(left->st.st_mode) && game_program(left->name);
    bool y = S_ISREG(right->st.st_mode) && game_program(right->name);
    return x == y ? strcmp(left->name, right->name) : x ? 1 : -1;
}
static bool valid_mode(const char *s) {
    return strlen(s) == 4 && s[0] == '0' && strspn(s, "01234567") == 4;
}
static bool resolve_item(const char *name, char path[512], struct stat *st) {
    bool dir = *name == '/' && game_path(path, name, true);
    return (dir || path_for(path, name)) && !lstat(path, st) &&
           (dir ? S_ISDIR(st->st_mode) : S_ISREG(st->st_mode) && st->st_nlink == 1);
}
static J *collect_tree(TreeItem **buffer, int *count, bool recursive) {
    TreeItem *items = *buffer;
    int capacity = 1;
    for (int i = 0; i < *count; i++) {
        if (!S_ISDIR(items[i].st.st_mode))
            continue;
        char path[512];
        if (!game_path(path, items[i].name, true))
            return error_msg("input", "子目录路径无效，未执行");
        DIR *d = opendir(path);
        if (!d)
            return error_msg("io", "无法完整列出目录，未执行。请先单独核对父目录权限");
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(d);
            if (!entry) {
                int err = errno;
                closedir(d);
                if (err)
                    return error_msg("io", "目录枚举中断，未执行");
                break;
            }
            const char *leaf = entry->d_name;
            if (IS(leaf, ".") || IS(leaf, ".."))
                continue;
            if (!recursive) {
                closedir(d);
                return error_msg("conflict", "目录非空，递归删除请用 --recursive");
            }
            if (*count >= capacity) {
                int grow = capacity < INT_MAX / 2 ? capacity * 2 : INT_MAX;
                TreeItem *next = grow > capacity && (size_t)grow <= SIZE_MAX / sizeof(*items)
                                     ? realloc(items, (size_t)grow * sizeof(*items))
                                     : NULL;
                if (!next) {
                    closedir(d);
                    return error_msg("memory", "无法完整分配目录清单，未执行");
                }
                *buffer = items = next;
                capacity = grow;
            }
            TreeItem *next = items + *count;
            *next = (TreeItem){0};
            if (!path_part(leaf) ||
                !path_format(next->name, sizeof(next->name), "%s/%s", items[i].name, leaf) ||
                !resolve_item(next->name, path, &next->st) || next->st.st_dev != items[0].st.st_dev) {
                closedir(d);
                return error_msg("input", "目录含链接、挂载点、非常规或不可访问的目标，未执行");
            }
            (*count)++;
        }
    }
    qsort(items, *count, sizeof(*items), tree_order);
    return NULL;
}

/* 删除和移动只接受具体对象，不能把标题根目录本身当成普通目录处理。 */
static bool title_root(const char *name) {
    if (container_dir(name))
        return true;
    if (strncmp(name, "/data/", 6))
        return false;
    const char *id = name + 6;
    if (!strncmp(id, "homebrew/", 9))
        id += 9;
    else if (!strncmp(id, "games/", 6))
        id += 6;
    return is_title(id);
}

static bool missing(const char *path) {
    struct stat st;
    return lstat(path, &st) != 0 && errno == ENOENT;
}

static bool parent_stat(const char *path, struct stat *st) {
    char dir[512];
    strcpy(dir, path);
    char *leaf = strrchr(dir, '/');
    if (!leaf)
        return false;
    *leaf = 0;
    return !lstat(dir, st) && S_ISDIR(st->st_mode);
}

static bool matches_entry(const TreeItem *item, const struct stat *now, bool children_removed) {
    if (!same_object(&item->st, now) || item->st.st_mode != now->st_mode)
        return false;
    /* 删除子项会改变目录时间，目录自身仍须为同一对象且只能由 rmdir 删除。 */
    if (children_removed && S_ISDIR(now->st_mode))
        return true;
    char tag[65];
    object_tag(now, tag);
    return IS(item->tag, tag);
}

static J *delete_items(TreeItem *items, int count, int dirs, double bytes, bool tree) {
    char path[512];
    struct stat now;
    int removed = 0;
    for (int i = count - 1; i >= 0; --i) {
        TreeItem *it = items + i;
        bool dir = S_ISDIR(it->st.st_mode);
        if (!resolve_item(it->name, path, &now) || !matches_entry(it, &now, removed > 0) ||
            !program_idle(it->name) || (dir ? rmdir(path) : unlink(path))) {
            J *e = removed ? unconfirmed("删除中途停止，部分项目已删除，请重新列出目录")
                           : error_msg("conflict", "目标变化、目录非空或主机不允许删除，未删除");
            NUM(e, "removed", removed);
            return e;
        }
        removed++;
        if (!missing(path)) {
            J *e = unconfirmed("无法核实删除后的路径状态，请先回查");
            NUM(e, "removed", removed);
            return e;
        }
    }
    J *out = success("file/delete");
    STR(out, "name", items->name);
    BOOL(out, "recursive", tree);
    BOOL(out, "permanent", true);
    NUM(out, "removed", removed);
    NUM(out, "files", count - dirs);
    NUM(out, "directories", dirs);
    NUM(out, "bytes", bytes);
    BOOL(out, "verified", true);
    return out;
}

/* 先独占保留目标名，避免在检查后覆盖已经出现的同名项。仅清理自己创建的空占位。 */
static J *move_item(TreeItem *item, const char *to, const struct stat *parent, int count) {
    char src[512], dst[512];
    struct stat now, dir, slot, found;
    bool folder = S_ISDIR(item->st.st_mode);
    if (!resolve_item(item->name, src, &now) || !matches_entry(item, &now, false) || !path_for(dst, to) ||
        !parent_stat(dst, &dir) || !same_object(parent, &dir) || !missing(dst))
        return error_msg("stale", "源对象或目标位置已改变，未移动");
    if (folder) {
        if (mkdir(dst, 0700))
            return error_msg("conflict", "目标已存在或无法创建目录，未移动");
        if (lstat(dst, &slot) || !S_ISDIR(slot.st_mode))
            return unconfirmed("无法核对目标占位目录");
    } else {
        int fd = open(dst, O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL, 0600);
        if (fd < 0)
            return error_msg("conflict", "目标已存在或无法创建文件，未移动");
        bool ok = !fstat(fd, &slot);
        close(fd);
        if (!ok)
            return unconfirmed("无法核对目标占位文件");
    }
    if (lstat(dst, &found) || !same_object(&slot, &found) || (!folder && found.st_size))
        return unconfirmed("目标占位发生变化，请核对两端，未提交移动");
    if (lstat(src, &now) || !matches_entry(item, &now, false) || rename(src, dst)) {
        if (lstat(dst, &found) || !same_object(&slot, &found) || (!folder && found.st_size) ||
            (folder ? rmdir(dst) : unlink(dst)))
            return unconfirmed("移动失败，目标可能留有空占位，请先核对两端");
        return error_msg("io", "移动未完成，目标占位已清理");
    }
    if (!missing(src) || !resolve_item(to, dst, &found) || !same_object(&item->st, &found) ||
        found.st_mode != item->st.st_mode || (!folder && found.st_size != item->st.st_size))
        return unconfirmed("移动后未能核实源路径和目标对象，请先回查两端");
    J *out = success("file/move");
    perm_fields(out, to, &found);
    STR(out, "source", item->name);
    STR(out, "destination", to);
    NUM(out, "moved", count);
    BOOL(out, "verified", true);
    return out;
}
static J *path_change(Request *r, TreeItem **buffer, bool moving, bool tree) {
    TreeItem *items = *buffer;
    const char *name = items->name, *to = strval(r->body, "destination");
    bool folder = S_ISDIR(items->st.st_mode);
    int count = 1, dirs = 0;
    struct stat parent;
    char path[512];
    if (moving) {
        size_t len = strlen(name);
        if (!*to || IS(name, to) || (folder && (*to != '/' || (!strncmp(name, to, len) && to[len] == '/'))) ||
            !path_for(path, to) || !parent_stat(path, &parent))
            return error_msg("input", "需要现有目录下的新目标路径，目录不能移入自身或工作区");
        if (!missing(path))
            return error_msg("conflict", "目标已存在或无法确认，不覆盖");
        if (parent.st_dev != items->st.st_dev)
            return error_msg("conflict", "不支持跨卷移动，源对象未改动");
    }
    if (folder) {
        J *failure = collect_tree(buffer, &count, moving || tree);
        items = *buffer;
        if (failure)
            return failure;
    }
    double bytes = 0;
    if (moving && !program_idle(to))
        return error_msg("busy", "目标游戏正在运行或状态未知，未移动");
    for (int i = 0; i < count; i++) {
        TreeItem *it = items + i;
        if (S_ISDIR(it->st.st_mode))
            dirs++;
        else
            bytes += (double)it->st.st_size;
        if (game_program(it->name)) {
            if (!program_idle(it->name))
                return error_msg("busy", "源游戏正在运行或状态未知，未执行");
            if (moving && folder) {
                char destination[512];
                if (!path_format(destination, sizeof(destination), "%s%s", to,
                                 it->name + strlen(items->name)))
                    return error_msg("input", "移动后主程序路径过长");
                if (!program_idle_at(destination, it->name))
                    return error_msg("busy", "目标游戏正在运行或状态未知，未移动");
            }
        }
        object_tag(&it->st, it->tag);
    }
    if (!moving)
        return delete_items(items, count, dirs, bytes, tree);

    return move_item(items, to, &parent, count);
}

static J *change_path(Request *r) {
    bool moving = IS(r->path, API "file/move");
    /* 旧版用 name 请求删除预览。拒绝旧报文，避免误把预览解释成删除。 */
    if (!moving) {
        J *field;
        EACH (field, r->body) {
            if (!IS(field->string, "path") && !IS(field->string, "recursive"))
                return error_msg("input", "删除仅接受 path 和可选的 recursive，旧版预览请求不会执行");
        }
    }
    const char *name = strval(r->body, moving ? "name" : "path");
    J *flag = ITEM(r->body, "recursive");
    char path[512];
    struct stat st;
    if (title_root(name) || !resolve_item(name, path, &st) || (flag && (moving || !cJSON_IsBool(flag))) ||
        (TRUEVAL(flag) && !S_ISDIR(st.st_mode)))
        return error_msg("input", "需要可访问的工作区文件或数据目录内的具体项目，不能操作整个卷或标题根目录");
    TreeItem *items = calloc(1, sizeof(TreeItem));
    if (!items)
        return error_msg("memory", "操作清单分配失败");
    strcpy(items->name, name);
    items->st = st;
    J *out = path_change(r, &items, moving, TRUEVAL(flag));
    free(items);
    return out;
}

/* 每次变更前检查当前路径和文件身份。失败时只恢复本次实际改过的同一对象。 */
static bool set_one(TreeItem *it, bool undo) {
    char path[512], tag[65];
    struct stat now;
    mode_t wanted = undo ? it->st.st_mode & 0777 : it->wanted;
    if (!resolve_item(it->name, path, &now) || !same_object(&it->st, &now))
        return false;
    int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | (S_ISDIR(now.st_mode) ? O_DIRECTORY : 0);
    int fd = open(path, flags);
    if (fd < 0 && errno != EACCES && errno != EPERM)
        return false;
    if ((fd >= 0 ? fstat(fd, &now) : lstat(path, &now)) || !same_object(&it->st, &now)) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    object_tag(&now, tag);
    if ((undo ? (now.st_mode & 07777) != it->wanted || now.st_uid != it->st.st_uid ||
                    now.st_gid != it->st.st_gid
              : !IS(tag, it->tag)) ||
        !program_idle(it->name)) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    int rc = fd >= 0 ? fchmod(fd, wanted) : fchmodat(AT_FDCWD, path, wanted, AT_SYMLINK_NOFOLLOW);
    int saved = errno;
    if (fd >= 0)
        close(fd);
    if (rc) {
        errno = saved;
        return false;
    }
    it->changed = !undo;
    return !lstat(path, &now) && same_object(&it->st, &now) && (now.st_mode & 07777) == wanted;
}

static J *mode_batch(TreeItem **buffer, bool tree, mode_t mode, mode_t files) {
    TreeItem *items = *buffer;
    int count = 1, dirs = 0, changes = 0, new_exec = 0, public_write = 0;
    if (tree) {
        J *failure = collect_tree(buffer, &count, true);
        items = *buffer;
        if (failure)
            return failure;
    }
    for (int i = 0; i < count; i++) {
        TreeItem *entry = items + i;
        mode_t old = entry->st.st_mode;
        bool dir = S_ISDIR(old);
        if (old & 07000)
            return error_msg("input", "目录内含特殊权限，未执行");
        if (dir)
            dirs++;
        entry->wanted = dir ? mode : files;
        object_tag(&entry->st, entry->tag);
        if ((old & 0777) == entry->wanted)
            continue;
        if (!program_idle(entry->name))
            return error_msg("busy", "目标游戏正在运行或无法核实目标状态，未改权限");
        changes++;
        if (!dir && (entry->wanted & ~old & 0111))
            new_exec++;
        if (entry->wanted & ~old & 0002)
            public_write++;
    }
    J *out = NULL;
    /* 子项先改。若后续失败，按父目录优先的顺序恢复。 */
    for (int i = count - 1; i >= 0; i--) {
        TreeItem *it = items + i;
        if ((it->st.st_mode & 0777) == it->wanted)
            continue;
        if (!set_one(it, false)) {
            int undone = 0, unverified = 0;
            for (int k = i; k < count; k++)
                if (items[k].changed) {
                    if (set_one(items + k, true))
                        undone++;
                    else
                        unverified++;
                }
            out = unverified ? unconfirmed("部分权限未能确认恢复，请逐项核对")
                             : error_msg("io", "对象变化或主机拒绝变更，本次已改项均已恢复");
            NUM(out, "restored", undone);
            NUM(out, "unverified", unverified);
            return out;
        }
    }
    out = success(changes ? "file/chmod" : "unchanged");
    STR(out, "name", items->name);
    STR(out, "kind", S_ISDIR(items->st.st_mode) ? "dir" : "file");
    mode_string(out, "before", items->st.st_mode);
    mode_string(out, "mode", mode);
    if (tree)
        mode_string(out, "file_mode", files);
    BOOL(out, "verified", true);
    BOOL(out, "recursive", tree);
    NUM(out, "directories", dirs);
    NUM(out, "files", count - dirs);
    NUM(out, "changes", changes);
    NUM(out, "adds_file_execute", new_exec);
    NUM(out, "adds_other_write", public_write);
    return out;
}
static J *permissions(Request *r) {
    const char *name = strval(r->body, "name");
    char path[512];
    struct stat st;
    if (!resolve_item(name, path, &st))
        return error_msg("input", "目标不存在、无法访问或不属于普通数据");
    if (IS(r->path, API "file/stat")) {
        J *info = success("file/stat");
        perm_fields(info, name, &st);
        return info;
    }
    if (container_dir(name))
        return error_msg("input", "请选择具体的数据目录或普通文件");
    const char *raw = strval(r->body, "mode"), *file_mode = strval(r->body, "file_mode");
    J *flag = ITEM(r->body, "recursive");
    bool tree = TRUEVAL(flag);
    if (!valid_mode(raw) || (flag && !cJSON_IsBool(flag)) || (tree && !S_ISDIR(st.st_mode)) ||
        (ITEM(r->body, "file_mode") && (!tree || !valid_mode(file_mode))))
        return error_msg("input", "需要 0000 至 0777 的八进制权限，只有目录支持递归");
    TreeItem *items = calloc(1, sizeof(TreeItem));
    if (!items)
        return error_msg("memory", "权限清单分配失败");
    strcpy(items->name, name);
    items->st = st;
    mode_t mode = (mode_t)strtoul(raw, NULL, 8);
    J *out = mode_batch(&items, tree, mode, *file_mode ? (mode_t)strtoul(file_mode, NULL, 8) : mode);
    free(items);
    return out;
}

/* 导出不沿用普通浏览的跳过策略。任一条目无法读取就中止，避免产生缺件备份。 */
static J *export_roots(Request *r) {
    const char *title = strval(r->body, "title"), *wanted = strval(r->body, "root");
    if (!is_title(title) || !safe_dir(DATA))
        return error_msg("input", "需要有效的标题编号");
    const char *roots[] = {"homebrew", "games", "data"};
    J *out = success("file/export-roots"), *list = ARR();
    PUT(out, "roots", list);
    for (size_t i = 0; i < COUNT(roots); i++) {
        const char *root = roots[i];
        if (!IS(wanted, "all") && !IS(wanted, root))
            continue;
        char base[512], dir[512];
        if (!path_format(base, sizeof(base), DATA "%s%s", i == 2 ? "" : "/", i == 2 ? "" : root) ||
            !path_format(dir, sizeof(dir), "%s/%s", base, title)) {
            DROP(out);
            return error_msg("input", "路径过长");
        }
        int state = directory_state(base);
        if (state == 1)
            state = directory_state(dir);
        if (state < 0) {
            DROP(out);
            return error_msg("io", "标题目录不可读或不是普通目录");
        }
        if (state)
            ADD(list, cJSON_CreateString(root));
    }
    if (!cJSON_GetArraySize(list)) {
        DROP(out);
        return error_msg("missing", "未找到所选标题的可导出目录");
    }
    return out;
}
static J *export_list(Request *r) {
    const char *folder = strval(r->body, "path");
    char path[512], tag[65], end[65];
    uint64_t offset;
    struct stat top;
    if (container_dir(folder) || !amount(r->body, "offset", &offset) || !game_path(path, folder, true) ||
        lstat(path, &top) || !S_ISDIR(top.st_mode))
        return error_msg("input", "无效的导出目录或位置");
    object_tag(&top, tag);
    if (offset && !IS(strval(r->body, "tag"), tag))
        return error_msg("stale", "导出目录已变化");
    DIR *dir = opendir(path);
    if (!dir)
        return error_msg("io", "导出目录不可读");
    J *out = success("file/export-list"), *items = ARR();
    PUT(out, "entries", items);
    STR(out, "tag", tag);
    mode_string(out, "mode", top.st_mode);
    uint64_t seen = 0;
    bool ok = true, more = false;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            ok = !errno && seen >= offset;
            break;
        }
        const char *leaf = entry->d_name;
        if (IS(leaf, ".") || IS(leaf, ".."))
            continue;
        if (seen++ < offset)
            continue;
        if (seen - offset > 1024) {
            more = true;
            break;
        }
        char child[512], full[512], stamp[65];
        struct stat st;
        if (!path_part(leaf) || !path_format(full, sizeof(full), "%s/%s", folder, leaf) ||
            strlen(full) >= 510 || !path_format(child, sizeof(child), "%s/%s", path, leaf) ||
            lstat(child, &st) ||
            (!S_ISDIR(st.st_mode) && (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0 ||
                                      (uint64_t)st.st_size > MAX_FILE))) {
            ok = false;
            break;
        }
        J *row = OBJ();
        perm_fields(row, leaf, &st);
        object_tag(&st, stamp);
        STR(row, "tag", stamp);
        ADD(items, row);
    }
    closedir(dir);
    if (!ok || lstat(path, &top)) {
        DROP(out);
        return error_msg("io", "存在无法导出的条目或目录读取失败，未跳过");
    }
    object_tag(&top, end);
    if (!IS(tag, end)) {
        DROP(out);
        return error_msg("stale", "导出目录已变化");
    }
    BOOL(out, "more", more);
    return out;
}

static J *list_dir(const char *name, J *body) {
    char root[512] = ROOT;
    bool external = *name != 0;
    if (external && !game_path(root, name, true))
        return error_msg("input", "目录不存在、含链接或不属于普通数据");
    struct stat st_root;
    char tag[65], end[65];
    uint64_t offset = 0;
    if (ITEM(body, "offset") && !amount(body, "offset", &offset))
        return error_msg("input", "无效的列表位置");
    if (lstat(root, &st_root) || !S_ISDIR(st_root.st_mode))
        return error_msg("io", "无法识别目录");
    object_tag(&st_root, tag);
    if (offset && !IS(strval(body, "tag"), tag))
        return error_msg("stale", "列表翻页时目录已变化");
    DIR *dir = opendir(root);
    if (!dir)
        return error_msg("io",
                         errno == EACCES || errno == EPERM ? "主机拒绝列出目录，请核对权限" : "目录不可读");
    J *out = success("file/list"), *items = ARR(), *dirs = ARR(), *modes = OBJ();
    struct dirent *entry;
    uint64_t count = 0;
    bool more = false;
    for (;;) {
        errno = 0;
        entry = readdir(dir);
        if (!entry)
            break;
        char path[512], full[512];
        const char *leaf = entry->d_name;
        off_t n = 0;
        if (!(external ? path_part(leaf) : safe_component(leaf)) ||
            (external && !path_format(full, sizeof(full), "%s/%s", name, leaf)))
            continue;
        bool sub = external && game_path(path, full, true);
        if (!sub && (!path_for(path, external ? full : leaf) || !regular_file(path, &n)))
            continue;
        if (++count <= offset)
            continue;
        if (count - offset > 1024) {
            more = true;
            break;
        }
        if (sub) {
            struct stat st;
            if (!lstat(path, &st) && S_ISDIR(st.st_mode))
                mode_string(modes, leaf, st.st_mode);
            ADD(dirs, cJSON_CreateString(leaf));
            continue;
        }
        J *file = OBJ();
        STR(file, "name", leaf);
        NUM(file, "bytes", (double)n);
        ADD(items, file);
    }
    bool complete = (more || !errno) && count >= offset;
    closedir(dir);
    if (!complete || lstat(root, &st_root) || (object_tag(&st_root, end), !IS(tag, end))) {
        DROP(items);
        DROP(dirs);
        DROP(modes);
        DROP(out);
        return error_msg("stale", "目录读取中断或内容已变化");
    }
    if (more || offset) {
        STR(out, "tag", tag);
        BOOL(out, "more", more);
    }
    PUT(out, "files", items);
    if (external) {
        STR(out, "path", name);
        PUT(out, "directories", dirs);
        PUT(out, "directory_modes", modes);
    } else {
        DROP(dirs);
        DROP(modes);
    }
    return out;
}
static J *metadata(const char *path, const char *name) {
    char hash[65];
    uint64_t size;
    if (!file_digest(path, hash, &size))
        return error_msg("io", "远程文件不存在或无法校验");
    J *out = success("file/info");
    STR(out, "name", name);
    STR(out, "sha256", hash);
    NUM(out, "bytes", (double)size);
    return out;
}
J *get_chunk(Request *r, const char *path, bool tail, const char *expected_tag) {
    off_t size;
    uint64_t offset;
    if (!regular_file(path, &size))
        return error_msg("input", "需要普通文件");
    if (tail)
        offset = (uint64_t)size > CHUNK ? (uint64_t)size - CHUNK : 0;
    else if (!amount(r->body, "offset", &offset) || offset > (uint64_t)size)
        return error_msg("input", "无效文件或下载位置");
    int fd = open(path, O_NOFOLLOW | O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return error_msg("io", "无法读取文件");
    struct stat opened;
    char tag[65];
    if (fstat(fd, &opened) || !S_ISREG(opened.st_mode) || opened.st_nlink != 1) {
        close(fd);
        return error_msg("io", "无法核对下载文件");
    }
    object_tag(&opened, tag);
    if (expected_tag && !IS(tag, expected_tag)) {
        close(fd);
        return error_msg("stale", "下载前文件已变化");
    }
    unsigned char *buf = malloc(CHUNK);
    char *text = malloc(CHUNK * 2 + 1);
    ssize_t n = buf && text ? pread(fd, buf, tail ? (size_t)(size - offset) : CHUNK, (off_t)offset) : -1;
    if (expected_tag) {
        if (fstat(fd, &opened))
            n = -1;
        else {
            object_tag(&opened, tag);
            if (!IS(tag, expected_tag))
                n = -1;
        }
    }
    close(fd);
    if (n < 0 || (tail && (uint64_t)n != (uint64_t)size - offset)) {
        free(buf);
        free(text);
        return error_msg("io", "下载分段读取失败");
    }
    static const char digits[] = "0123456789abcdef";
    for (ssize_t i = 0; i < n; ++i) {
        text[2 * i] = digits[buf[i] >> 4];
        text[2 * i + 1] = digits[buf[i] & 15];
    }
    text[n * 2] = 0;
    J *out = success(tail ? "file/tail" : IS(r->path, API "save/get") ? "save/get" : "file/get");
    if (tail)
        NUM(out, "bytes", (double)size);
    NUM(out, "offset", (double)offset);
    STR(out, "data", text);
    free(buf);
    free(text);
    return out;
}
/* 每次读取固定一个文件长度。位置锚点用来识别同名文件被截断、重写或替换。 */
static bool log_anchor(int fd, off_t end, char out[65]) {
    uint8_t b[128];
    size_t n = end > 128 ? 128 : (size_t)end;
    if (n && pread(fd, b, n, end - n) != (ssize_t)n)
        return false;
    digest(b, n, out);
    return true;
}

static J *log_chunk(Request *r, const char *path) {
    uint64_t off, limit;
    if (IS(r->path, API "file/log-snapshot"))
        off = limit = 0;
    else if (!amount(r->body, "offset", &off) || !amount(r->body, "limit", &limit) || limit > CHUNK)
        return error_msg("input", "无效的日志偏移或窗口");
    struct stat st, now;
    if (lstat(path, &st)) {
        if (errno == ENOENT)
            return error_msg("missing", "日志暂时不存在");
        return error_msg("io", "无法读取日志属性");
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1)
        return error_msg("input", "需要普通日志文件");
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 || fstat(fd, &now) || !same_object(&st, &now) || now.st_size < 0) {
        if (fd >= 0)
            close(fd);
        return error_msg("stale", "日志已变化，请使用原游标重试");
    }
    const char *anchor = strval(r->body, "anchor");
    char before[65], after[65], id[65], info[96];
    snprintf(info, sizeof(info), "%ju:%ju", (uintmax_t)now.st_dev, (uintmax_t)now.st_ino);
    digest(info, strlen(info), id);
    if (IS(r->path, API "file/log-snapshot")) {
        char hash[65];
        bool ok = (uint64_t)now.st_size <= MAX_FILE && prefix_digest(fd, (uint64_t)now.st_size, hash);
        close(fd);
        if (!ok)
            return error_msg("stale", "日志过大或读取时已截断，无法生成快照摘要");
        J *out = success("file/log-snapshot");
        STR(out, "name", strval(r->body, "name"));
        STR(out, "sha256", hash);
        STR(out, "id", id);
        NUM(out, "bytes", (double)now.st_size);
        return out;
    }
    const char *expected = strval(r->body, "id");
    if (off > (uint64_t)now.st_size || (*expected && !IS(id, expected)) ||
        !log_anchor(fd, (off_t)off, before) || (*anchor && !IS(anchor, before))) {
        close(fd);
        return error_msg("stale", "该日志已轮转或原位置不再匹配");
    }
    uint64_t avail = (uint64_t)now.st_size - off;
    size_t n = avail < limit ? (size_t)avail : (size_t)limit;
    uint8_t *buf = malloc(n + 1);
    char *hex = malloc(n * 2 + 1);
    char check[65];
    bool ok = buf && hex && (!n || pread(fd, buf, n, off) == (ssize_t)n) && log_anchor(fd, off + n, after) &&
              log_anchor(fd, off, check) && IS(before, check);
    close(fd);
    if (!ok) {
        free(buf);
        free(hex);
        return error_msg("stale", "读取窗口已变化，请使用原游标重试");
    }
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        hex[i * 2] = digits[buf[i] >> 4];
        hex[i * 2 + 1] = digits[buf[i] & 15];
    }
    hex[2 * n] = 0;
    J *out = success("file/read-log");
    STR(out, "id", id);
    STR(out, "anchor", after);
    STR(out, "data", hex);
    NUM(out, "bytes", (double)now.st_size);
    NUM(out, "offset", (double)off);
    free(buf);
    free(hex);
    return out;
}

void close_upload(void) {
    if (*transfer.token && safe_dir(ROOT) && regular_file(transfer.stage, NULL))
        unlink(transfer.stage);
    memset(&transfer, 0, sizeof(transfer));
}
static bool expired(void) {
    time_t now = time(NULL);
    return now < transfer.updated || now - transfer.updated > 300;
}

/* 任务标记用于有条件取消，不把分段写入凭据放进查询结果。 */
static void upload_marker(char marker[65]) {
    digest(transfer.token, strlen(transfer.token), marker);
}
static J *upload_status(Request *r) {
    J *out = success("file/upload-status");
    bool active = *transfer.token && !expired();
    BOOL(out, "active", active);
    if (!active)
        return out;
    BOOL(out, "owned", transfer.peer == r->peer);
    if (transfer.peer == r->peer) {
        char marker[65];
        upload_marker(marker);
        STR(out, "task", marker);
        STR(out, "name", transfer.name);
        STR(out, "sha256", transfer.expected);
        NUM(out, "bytes", (double)transfer.size);
        NUM(out, "offset", (double)transfer.offset);
    }
    return out;
}
static J *resume_upload(Request *r) {
    J *b = r->body;
    const char *mode = strval(b, "mode");
    uint64_t size;
    if (r->peer != transfer.peer || !IS(strval(b, "name"), transfer.name) || !amount(b, "bytes", &size) ||
        size != transfer.size || !IS(strval(b, "sha256"), transfer.expected) ||
        (ITEM(b, "mode") != NULL) != transfer.explicit_mode ||
        (transfer.explicit_mode && (!valid_mode(mode) || strtoul(mode, NULL, 8) != transfer.mode)) ||
        (ITEM(b, "upsert") != NULL) != transfer.upsert || (transfer.upsert && !TRUEVAL(ITEM(b, "upsert"))) ||
        (ITEM(b, "replace") != NULL) != transfer.replace ||
        (transfer.replace && !TRUEVAL(ITEM(b, "replace"))) ||
        ((*transfer.previous && !transfer.upsert && !transfer.replace)
             ? !IS(strval(b, "previous"), transfer.previous)
             : ITEM(b, "previous") != NULL))
        return error_msg("busy", "另有上传任务，使用 file upload-status 查看进度");
    if (!program_idle(transfer.name)) {
        close_upload();
        return error_msg("busy", "目标游戏已启动或状态未知，已释放暂存任务");
    }
    char prefix[65], token[33];
    if (!safe_dir(ROOT) || !file_digest(transfer.stage, prefix, &size) || size != transfer.offset) {
        close_upload();
        return error_msg("mismatch", "暂存长度异常，任务已释放");
    }
    if (!random_hex(token))
        return error_msg("io", "无法恢复上传任务");
    memcpy(transfer.token, token, sizeof(token));
    transfer.updated = time(NULL);
    J *out = success("file/begin");
    STR(out, "upload", transfer.token);
    STR(out, "prefix_sha256", prefix);
    NUM(out, "offset", (double)transfer.offset);
    NUM(out, "chunk", CHUNK);
    return out;
}

static J *begin(Request *r, const char *name, const char *path, bool ready) {
    const char *hash = strval(r->body, "sha256");
    uint64_t size;
    struct stat st;
    if (!is_hash(hash) || !amount(r->body, "bytes", &size))
        return error_msg("input", "文件长度或哈希无效");
    if (game_program(name)) {
        if (!size)
            return error_msg("input", "主程序不能为空");
        if (!program_idle(name))
            return error_msg("busy", "目标游戏正在运行或无法核实目标状态，未更新主程序");
    }
    if (*transfer.token && !expired())
        return error_msg("busy", "已有文件正在上传");
    const char *raw_mode = strval(r->body, "mode");
    if (ITEM(r->body, "mode") && !valid_mode(raw_mode))
        return error_msg("input", "上传权限需要 0000 至 0777 的八进制字符串");
    mode_t previous_mode = 0;
    const char *previous = strval(r->body, "previous");
    char automatic[65];
    bool upsert = ITEM(r->body, "upsert") != NULL;
    if (upsert || ITEM(r->body, "replace")) {
        if (!TRUEVAL(ITEM(r->body, upsert ? "upsert" : "replace")) || ITEM(r->body, "previous") ||
            *name != '/' || (upsert && (ITEM(r->body, "replace") || game_program(name))))
            return error_msg("input", "自动核对原件只适用于游戏数据，不能组合多种替换方式");
        if (!upsert || !missing(path)) {
            if (!file_digest(path, automatic, NULL))
                return error_msg("conflict", "无法读取替换原件，请核对路径和权限");
            previous = automatic;
        }
    }
    if (ITEM(r->body, "previous") || *previous) {
        char actual[65];
        if (*name != '/' || !is_hash(previous))
            return error_msg("input", "仅游戏数据可指定旧文件摘要");
        if (!file_digest(path, actual, NULL) || !IS(actual, previous) || lstat(path, &st) ||
            !S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & 07000))
            return error_msg("conflict", "旧文件缺失、摘要不匹配或有特殊权限，未替换");
        previous_mode = st.st_mode & 0777;
    } else if (!lstat(path, &st) || errno != ENOENT)
        return error_msg("conflict", "同名文件已经存在，未覆盖");
    if (!space_for(ready ? ROOT : STATE, size))
        return error_msg("space", "工作区空间不足或无法核对剩余空间");
    mode_t mode = *raw_mode ? (mode_t)strtoul(raw_mode, NULL, 8) : (*previous ? previous_mode : 0600);
    if (!make_directory(ROOT))
        return error_msg("io", "无法建立文件工作区");
    if (*transfer.token)
        close_upload();
    Upload next = {.peer = r->peer,
                   .size = size,
                   .updated = time(NULL),
                   .mode = mode,
                   .previous_mode = previous_mode,
                   .explicit_mode = *raw_mode != 0,
                   .upsert = upsert,
                   .replace = ITEM(r->body, "replace") != NULL};
    if (!random_hex(next.token) ||
        !path_format(next.stage, sizeof(next.stage), ROOT "/.part-%s", next.token) ||
        !store_new(next.stage, "", 0))
        return error_msg("io", "无法建立暂存文件");
    memcpy(next.expected, hash, 65);
    if (*previous)
        memcpy(next.previous, previous, 65);
    memcpy(next.name, name, strlen(name) + 1);
    transfer = next;
    J *out = success("file/begin");
    NUM(out, "offset", 0);
    STR(out, "upload", next.token);
    NUM(out, "chunk", CHUNK);
    return out;
}
static J *put_chunk(Request *r) {
    uint64_t pos;
    off_t size;
    const char *text = strval(r->body, "data");
    size_t chars = strlen(text);
    if (!amount(r->body, "offset", &pos) || pos != transfer.offset || !chars || chars > 2 * CHUNK ||
        chars % 2 || (uint64_t)(chars / 2) > transfer.size - pos || !regular_file(transfer.stage, &size) ||
        (uint64_t)size != pos)
        return error_msg("conflict", "上传位置不匹配，未写入");
    size_t n = chars / 2;
    unsigned char *buf = malloc(n);
    if (!buf)
        return error_msg("memory", "分段缓冲区分配失败");
    const char *digits = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        const char *a = strchr(digits, text[i * 2]), *b = strchr(digits, text[i * 2 + 1]);
        if (!a || !b) {
            free(buf);
            return error_msg("input", "无效的分段数据");
        }
        buf[i] = (unsigned char)((a - digits) * 16 + (b - digits));
    }
    int fd = open(transfer.stage, O_WRONLY | O_APPEND | O_NOFOLLOW);
    bool ok = fd >= 0 && write(fd, buf, n) == (ssize_t)n;
    if (fd >= 0 && close(fd))
        ok = false;
    free(buf);
    if (!ok) {
        close_upload();
        return error_msg("io", "分段写入异常，未发布文件");
    }
    transfer.offset += n;
    transfer.updated = time(NULL);
    J *out = success("file/part");
    NUM(out, "offset", (double)transfer.offset);
    return out;
}
/* 先打开已核验的副本，再设置最终权限。即使设为 0000，仍能通过原描述符回读。 */
static J *publish_upload(const char *path, bool replace) {
    const char *candidate = replace ? transfer.stage : path;
    struct stat before, opened, now;
    if (!regular_file(candidate, NULL) || lstat(candidate, &before))
        return unconfirmed("无法确认上传副本，请回查路径");
    int fd = open(candidate, O_RDWR | O_NOFOLLOW | O_NONBLOCK);
    bool ready = fd >= 0 && !fstat(fd, &opened) && same_object(&before, &opened) &&
                 (uint64_t)opened.st_size == transfer.size &&
                 ((opened.st_mode & 07777) == transfer.mode || !fchmod(fd, transfer.mode)) && !fsync(fd) &&
                 !fstat(fd, &opened) && (opened.st_mode & 07777) == transfer.mode &&
                 !lstat(candidate, &now) && same_object(&opened, &now);
    if (!ready) {
        if (fd >= 0)
            close(fd);
        if (replace)
            return error_msg("io", "无法设置暂存文件权限，原件未替换");
        return unconfirmed("新文件已复制，权限未核实，请用 file stat 回查");
    }
    if (replace && !program_idle(transfer.name)) {
        close(fd);
        return error_msg("busy", "目标游戏已启动或状态未知，未替换");
    }
    if (replace && rename(candidate, path)) {
        int err = errno;
        close(fd);
        return file_failure(error_msg("io", "无法原子替换，已保留备份"), transfer.name, "rename", err);
    }
    char hash[65];
    uint64_t size;
    bool ok = fd_digest(fd, hash, &size) && size == transfer.size && IS(hash, transfer.expected) &&
              !lstat(path, &now) && same_object(&opened, &now) && (now.st_mode & 07777) == transfer.mode &&
              (uint64_t)now.st_size == size;
    if (close(fd) || !ok)
        return unconfirmed("发布后内容或权限未核实，请先回查目标");
    J *out = success("file/info");
    STR(out, "name", transfer.name);
    STR(out, "sha256", hash);
    NUM(out, "bytes", (double)size);
    mode_string(out, "mode", now.st_mode);
    STR(out, "publish", replace ? "replace" : "exclusive_copy");
    return out;
}
static J *replace_verified(const char *path) {
    char backup[512], leaf[64], nonce[33], hash[65], checked[512];
    uint64_t size;
    struct stat st;
    J *out;
    if (!regular_file(path, NULL) || lstat(path, &st) || (st.st_mode & 07777) != transfer.previous_mode ||
        !file_digest(path, hash, &size) || !IS(hash, transfer.previous)) {
        close_upload();
        return error_msg("conflict", "原文件已变化，未替换");
    }
    if (!random_hex(nonce) || !path_format(leaf, sizeof(leaf), "previous-%s.bak", nonce) ||
        !path_for(backup, leaf) || !space_for(ROOT, size) || !copy_verify(path, backup, transfer.previous)) {
        close_upload();
        return error_msg("io", "备份或备份回读失败，未替换");
    }
    if (!path_for(checked, transfer.name) || !IS(checked, path) || !file_digest(path, hash, NULL) ||
        lstat(path, &st) || (st.st_mode & 07777) != transfer.previous_mode || !IS(hash, transfer.previous)) {
        out = error_msg("conflict", "备份期间原文件发生变化，未替换");
    } else if (!program_idle(transfer.name)) {
        out = error_msg("busy", "备份期间目标游戏已启动或状态未知，未替换");
    } else {
        out = publish_upload(path, true);
    }
    mode_string(out, "previous_mode", transfer.previous_mode);
    STR(out, "backup", leaf);
    STR(out, "previous", transfer.previous);
    close_upload();
    return out;
}
static J *commit(void) {
    if (transfer.offset != transfer.size)
        return error_msg("conflict", "尚未上传完整文件");
    int fd = open(transfer.stage, O_WRONLY | O_NOFOLLOW);
    bool synced = fd >= 0 && fsync(fd) == 0;
    if (fd >= 0)
        close(fd);
    char hash[65], path[512];
    uint64_t size;
    if (!synced || !file_digest(transfer.stage, hash, &size) || size != transfer.size ||
        !IS(hash, transfer.expected)) {
        close_upload();
        return error_msg("mismatch", "暂存文件校验失败，未发布");
    }
    if (!path_for(path, transfer.name)) {
        close_upload();
        return error_msg("input", "文件路径无效或已变化");
    }
    if (!program_idle(transfer.name)) {
        close_upload();
        return error_msg("busy", "上传期间目标游戏已启动或状态未知，未发布");
    }
    if (*transfer.previous)
        return replace_verified(path);
    /* 主机卷不保证硬链接及其错误码。两端都用独占新建、同步和摘要回读。
       copy_verify 使用 O_CREAT | O_EXCL，目标已有文件或链接时绝不覆盖。 */
    if (!space_for(ROOT, transfer.size)) {
        close_upload();
        return error_msg("space", "工作区需要额外的复制空间");
    }
    if (!copy_verify(transfer.stage, path, transfer.expected)) {
        int err = errno;
        J *out = file_failure(error_msg("io", "目标存在或独占复制回读失败，先核对目标文件"), transfer.name,
                              "copy", err);
        close_upload();
        return out;
    }
    J *out = publish_upload(path, false);
    if (unlink(transfer.stage)) {
        DROP(out);
        out = unconfirmed("暂存文件仍在，请在主机上检查工作目录");
    }
    memset(&transfer, 0, sizeof(transfer));
    return out;
}
J *file_failure(J *out, const char *path, const char *phase, int err) {
    STR(out, "failed_path", path);
    STR(out, "phase", phase);
    if (err)
        NUM(out, "errno", err);
    return out;
}

/* 依据实际身份选择权限位，不改变目录属主或无关的访问位。 */
static mode_t parent_bits(const struct stat *st, mode_t owner_bits) {
    if (st->st_uid == geteuid())
        return owner_bits;
    if (st->st_gid == getegid())
        return owner_bits >> 3;
    int n = getgroups(0, NULL);
    if (n > 0) {
        gid_t *groups = calloc((size_t)n, sizeof(*groups));
        if (!groups)
            return 0;
        int got = getgroups(n, groups);
        for (int i = 0; i < got; i++)
            if (groups[i] == st->st_gid) {
                free(groups);
                return owner_bits >> 3;
            }
        free(groups);
        if (got < 0)
            return 0;
    }
    return n < 0 ? 0 : owner_bits >> 6;
}

/* 仅处理本次写入的直接父目录。结束时核对原对象并恢复。 */
J *prepare_parent(TreeItem *parent, const char *name, mode_t add, const struct stat *expected) {
    if (*name != '/')
        return NULL;
    const char *leaf = strrchr(name, '/');
    char path[512];
    if (strlen(name) >= 510 || leaf == name || !path_part(leaf + 1))
        return error_msg("input", "游戏文件名无效");
    memcpy(parent->name, name, (size_t)(leaf - name));
    if (!game_path(path, parent->name, true) || lstat(path, &parent->st) || !S_ISDIR(parent->st.st_mode))
        return error_msg("input", "游戏父目录无效");
    if (expected && !same_object(&parent->st, expected))
        return error_msg("conflict", "上传期间父目录已替换，未写入");
    if (container_dir(parent->name))
        return NULL;
    mode_t old = parent->st.st_mode & 07777;
    add = parent_bits(&parent->st, add);
    if ((old & add) != add && !(old & 07000)) {
        object_tag(&parent->st, parent->tag);
        parent->wanted = old | add;
        errno = 0;
        if (!set_one(parent, false)) {
            int err = errno;
            return file_failure(error_msg("io", "无法临时设置父目录权限"), name, "prepare_parent", err);
        }
    }
    return NULL;
}
J *finish_parent(TreeItem *parent, J *result, bool destination) {
    if (!parent->changed)
        return result;
    errno = 0;
    bool restored = set_one(parent, true);
    if (!restored) {
        int err = errno;
        J *failure = file_failure(unconfirmed("父目录权限恢复未核实，请核对目录及文件状态"), parent->name,
                                  "restore_parent", err);
        if (*strval(result, "backup"))
            STR(failure, "backup", strval(result, "backup"));
        if (ITEM(result, "destination_parent_restored")) {
            BOOL(failure, "destination_parent_restored",
                 TRUEVAL(ITEM(result, "destination_parent_restored")));
            STR(failure, "destination_parent_path", strval(result, "destination_parent_path"));
            STR(failure, "destination_parent_mode", strval(result, "destination_parent_mode"));
        }
        if (ITEM(result, "removed"))
            NUM(failure, "removed", integer(result, "removed", 0));
        DROP(result);
        result = failure;
    }
    BOOL(result, destination ? "destination_parent_restored" : "parent_restored", restored);
    STR(result, destination ? "destination_parent_path" : "parent_path", parent->name);
    mode_string(result, destination ? "destination_parent_mode" : "parent_mode", parent->st.st_mode);
    return result;
}
static J *change_with_access(Request *r) {
    bool moving = IS(r->path, API "file/move");
    const char *from = strval(r->body, moving ? "name" : "path");
    const char *to = strval(r->body, "destination");
    size_t n = strlen(from);
    if (!n || title_root(from) ||
        (moving && (!*to || title_root(to) || (!strncmp(from, to, n) && to[n] == '/'))))
        return error_msg("input", "不能操作整个标题根目录或移入自身");
    TreeItem src = {0}, dst = {0};
    J *result = prepare_parent(&src, from, 0300, NULL);
    if (!result && moving)
        result = prepare_parent(&dst, to, 0300, NULL);
    if (!result)
        result = change_path(r);
    result = finish_parent(&dst, result, true);
    return finish_parent(&src, result, false);
}
static J *upload_request(Request *r, bool finish, bool ready) {
    const char *name = finish ? transfer.name : strval(r->body, "name");
    char path[512];
    TreeItem parent = {0};
    J *result = NULL;
    bool started = false;
    if (!finish && *transfer.token && !expired())
        return resume_upload(r);
    if (finish && transfer.offset != transfer.size)
        return error_msg("conflict", "尚未上传完整文件");
    result = prepare_parent(&parent, name, finish ? 0300 : 0100, finish ? &transfer.parent : NULL);
    if (result)
        goto done;
    if (finish)
        result = commit();
    else if (path_for(path, name)) {
        result = begin(r, name, path, ready);
        started = TRUEVAL(ITEM(result, "ok"));
        if (started)
            transfer.parent = parent.st;
    } else
        goto invalid;
    goto done;
invalid:
    result = error_msg("input", "游戏目录或文件路径无效，未写入");
done:
    result = finish_parent(&parent, result, false);
    if ((finish || started) && *transfer.token && !TRUEVAL(ITEM(result, "ok")))
        close_upload();
    return result;
}
J *file_api(Request *r) {
    int state = directory_state(ROOT);
    if (state < 0)
        return error_msg("io", "无法打开文件工作区");
    if (IS(r->path, API "file/delete") || IS(r->path, API "file/move"))
        return change_with_access(r);
    if (IS(r->path, API "file/stat") || IS(r->path, API "file/chmod"))
        return permissions(r);
    if (IS(r->path, API "file/export-roots"))
        return export_roots(r);
    if (IS(r->path, API "file/export-list"))
        return export_list(r);
    if (IS(r->path, API "file/list")) {
        const char *dir = strval(r->body, "path");
        if (ITEM(r->body, "path") && !*dir)
            return error_msg("input", "目录参数无效");
        if (state || *dir)
            return list_dir(dir, r->body);
        J *out = success("file/list");
        PUT(out, "files", ARR());
        return out;
    }
    if (IS(r->path, API "file/upload-status"))
        return upload_status(r);
    if (IS(r->path, API "file/cancel") && ITEM(r->body, "task")) {
        char marker[65];
        uint64_t offset;
        upload_marker(marker);
        if (!*transfer.token || r->peer != transfer.peer || !IS(strval(r->body, "task"), marker) ||
            !IS(strval(r->body, "name"), transfer.name) || !amount(r->body, "offset", &offset) ||
            offset != transfer.offset)
            return error_msg("conflict", "任务或进度已变化，未取消");
        close_upload();
        return success("file/cancel");
    }
    if (IS(r->path, API "file/begin"))
        return upload_request(r, false, state == 1);
    if (IS(r->path, API "file/part") || IS(r->path, API "file/commit") || IS(r->path, API "file/cancel")) {
        if (!*transfer.token || r->peer != transfer.peer || !IS(transfer.token, strval(r->body, "upload")))
            return error_msg("conflict", "没有匹配的上传任务");
        if (expired()) {
            close_upload();
            return error_msg("stale", "上传已过期，未发布文件");
        }
        if (IS(r->path, API "file/part"))
            return put_chunk(r);
        if (IS(r->path, API "file/commit"))
            return upload_request(r, true, state == 1);
        close_upload();
        return success("file/cancel");
    }
    char path[512];
    const char *name = strval(r->body, "name");
    if (!path_for(path, name))
        return error_msg("input", "请提供工作区文件名或有效的普通数据绝对路径");
    if (IS(r->path, API "file/read-log") || IS(r->path, API "file/log-snapshot"))
        return log_chunk(r, path);
    if (IS(r->path, API "file/info"))
        return metadata(path, name);
    if (IS(r->path, API "file/get"))
        return get_chunk(r, path, false, ITEM(r->body, "tag") ? strval(r->body, "tag") : NULL);
    if (IS(r->path, API "file/tail"))
        return get_chunk(r, path, true, NULL);
    return error_msg("route", "未知文件操作");
}
