/*
 * disclaim PROGRAM [ARGS...]: become PROGRAM (same process), responsible
 * for itself. macOS attributes a process's use of the camera and
 * microphone to the app responsible for it: by default whatever app
 * started the shell that started QEMU (Terminal, an IDE, ...), which may not
 * be able to ask for them. Disclaimed, QEMU is its own: run from the
 * "iOS 6 Emulator" bundle (tools/boot.sh), whose Info.plist says why it
 * wants them, so macOS asks the user for it by that name.
 */
#include <spawn.h>
#include <stdio.h>
#include <string.h>

extern char **environ;
int responsibility_spawnattrs_setdisclaim(posix_spawnattr_t *attrs, int disclaim)
    __attribute__((weak_import));

int main(int argc, char **argv)
{
    posix_spawnattr_t attr;
    int err;

    if (argc < 2) {
        fprintf(stderr, "usage: disclaim PROGRAM [ARGS...]\n");
        return 2;
    }
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC);
    if (responsibility_spawnattrs_setdisclaim) {
        responsibility_spawnattrs_setdisclaim(&attr, 1);
    }
    err = posix_spawn(NULL, argv[1], NULL, &attr, argv + 1, environ);
    fprintf(stderr, "disclaim: %s: %s\n", argv[1], strerror(err));
    return 127;
}
