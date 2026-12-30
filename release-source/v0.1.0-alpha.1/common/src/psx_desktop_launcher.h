#ifndef PSX_DESKTOP_LAUNCHER_H
#define PSX_DESKTOP_LAUNCHER_H
#include <SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

int psx_windows_cli_main(int argc, char **argv);
static const char *g_windows_data_root;

static int launcher_directory(const char *path, size_t capacity) {
    struct stat info;
    return path && path[0] && strlen(path) < capacity &&
           stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static int psx_run_windows_launcher(int argc, char **argv, char *state, size_t capacity,
                                    void *(*run)(void *)) {
    SDL_SetMainReady();
    if (argc > 1 && strcmp(argv[1], "--data-root") && strcmp(argv[1], "--state-dir")) {
        return psx_windows_cli_main(argc, argv);
    }

    char *base = SDL_GetBasePath();
    if (!launcher_directory(base, capacity)) {
        SDL_free(base);
        return 1;
    }
    snprintf(state, capacity, "%s", base);
    SDL_free(base);

    const char *data = NULL;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 >= argc || !launcher_directory(argv[i + 1], capacity)) {
            fprintf(stderr, "Expected an existing directory after %s.\n", argv[i]);
            return 2;
        }
        if (!strcmp(argv[i], "--data-root")) data = argv[i + 1];
        else if (!strcmp(argv[i], "--state-dir")) snprintf(state, capacity, "%s", argv[i + 1]);
        else return 2;
    }
    g_windows_data_root = data ? data : state;
    return (int)(intptr_t)run(NULL);
}
#endif
