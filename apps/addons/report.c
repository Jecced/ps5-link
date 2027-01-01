/* 随包的离线示例。无网络、无常驻任务。只写入一次应用检查结果。 */
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <fcntl.h>

#ifdef SPACE_REPORT
#define NAME "pslinkspace"
#else
#define NAME "pslinkclock"
#endif
#define RECEIPT "/data/ps5-link/" NAME
int main(void) {
    char token[33] = {0};
    int input = open(RECEIPT ".request", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (input < 0)
        return 0;
    int count = (int)read(input, token, sizeof(token));
    close(input);
    if (count != 32 || strspn(token, "0123456789abcdef") != 32)
        return 1;
    if (unlink(RECEIPT ".request"))
        return 1;
    uint64_t value = 0;
#ifdef SPACE_REPORT
    struct statfs st;
    if (statfs("/user", &st) || st.f_bavail < 0)
        return 1;
    value = (uint64_t)st.f_bavail * st.f_bsize;
#else
    value = (uint64_t)time(NULL);
#endif
    char report[176];
    int n = snprintf(report, sizeof(report), "{\"nonce\":\"%s\",\"value\":%" PRIu64 "}\n", token, value);
    int fd = open(RECEIPT ".new", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0)
        return 1;
    int ok = write(fd, report, (size_t)n) == n && !fsync(fd);
    if (close(fd))
        ok = 0;
    if (ok && !rename(RECEIPT ".new", RECEIPT ".json"))
        return 0;
    unlink(RECEIPT ".new");
    return 1;
}
