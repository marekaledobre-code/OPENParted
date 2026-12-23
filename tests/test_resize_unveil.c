/* Run without root: reproduce tool trust failure under the device sandbox. */
#include "pm_image.h"
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int sandbox_check(int prepare)
{
    const char *paths[] = { "/dev", "/etc", "/usr/lib", "/usr/libexec",
        "/usr/share", "/sbin", "/usr/local/sbin", "/usr/local/lib",
        "/usr/local/share", NULL };
    const char *perms[] = { "rw", "r", "r", "r", "r", "rx", "rx", "r", "r" };
    struct stat st;
    int i, fd, available;

    if (!pm_ext_resize_available()) {
        fprintf(stderr, "Fixture requires installed, trusted ext tools\n");
        return 1;
    }
    if (prepare) pm_ext_resize_prepare();
    for (i = 0; paths[i]; i++)
        if (unveil(paths[i], perms[i]) == -1) return 1;
    if (unveil(NULL, NULL) == -1 ||
        pledge("stdio rpath wpath cpath proc exec disklabel", NULL) == -1)
        return 1;
    available = pm_ext_resize_available();
    /* Ancestors and unrelated files remain hidden in both variants. */
    errno = 0;
    if (lstat("/usr", &st) != -1 || errno != ENOENT) return 1;
    errno = 0;
    if (lstat("/usr/local", &st) != -1 || errno != ENOENT) return 1;
    errno = 0;
    fd = open("/usr/bin/uname", O_RDONLY);
    if (fd >= 0 || errno != ENOENT) return 1;
    if (lstat("/usr/local/sbin/e2fsck", &st) != 0 ||
        lstat("/usr/local/sbin/resize2fs", &st) != 0) return 1;
    if (available != prepare) return 1;
    if (prepare) {
        /* A lost metadata handle must cause refusal, never cached success. */
        closefrom(3);
        if (pm_ext_resize_available()) return 1;
    }
    return 0;
}

int main(void)
{
    int prepare, status;
    pid_t pid;
    for (prepare = 0; prepare <= 1; prepare++) {
        pid = fork();
        if (pid == -1) return 1;
        if (pid == 0) _exit(sandbox_check(prepare));
        if (waitpid(pid, &status, 0) != pid ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0) return 1;
        puts(prepare ? "RESIZE_UNVEIL PASS: trusted tools remain available; sandbox unchanged"
                     : "RESIZE_UNVEIL REPRODUCED: hidden ancestor metadata blocks trusted tools");
    }
    return 0;
}
