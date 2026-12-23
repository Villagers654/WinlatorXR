// SPDX-License-Identifier: GPL-3.0-or-later
// Android installs executables in nativeLibraryDir. The rest of the Proton
// tree stays together in private storage so ntdll can locate its PE files.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

// Wine's preloader publishes its reserved address ranges and debug link map
// through these two data symbols in the loader executable.
__attribute__((visibility("default"))) void *wine_main_preload_info;
__attribute__((visibility("default"))) void *wine_r_debug;

int main(int argc, char **argv) {
    const char *path = getenv("WXR_NTDLL");
    if (!path || path[0] != '/') {
        fputs("Missing path to Proton ntdll\n", stderr);
        return 1;
    }
    void *library = dlopen(path, RTLD_NOW);
    if (!library) {
        fprintf(stderr, "Cannot load Proton ntdll: %s\n", dlerror());
        return 1;
    }
    void (*start)(int, char **) = dlsym(library, "__wine_main");
    if (!start) {
        fprintf(stderr, "Missing Proton entry point: %s\n", dlerror());
        return 1;
    }
    start(argc, argv);
    return 1;
}
