#include "wrap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <process.h>
#define access _access
#define PATH_SEPARATOR ';'
#define DIR_SEPARATOR '\\'
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define PATH_SEPARATOR ':'
#define DIR_SEPARATOR '/'
#endif

#ifndef JBO_WRAP_SCRIPT_SOURCE
#define JBO_WRAP_SCRIPT_SOURCE "scripts/jbo-wrap.py"
#endif

static int file_exists(const char *path) {
    return access(path, 0) == 0;
}

static int sibling_script(const char *exe, char *out, size_t cap) {
    if (!exe || !*exe) return 0;
    const char *slash = strrchr(exe, '/');
#ifdef _WIN32
    const char *backslash = strrchr(exe, '\\');
    if (backslash && (!slash || backslash > slash)) slash = backslash;
#endif
    if (slash) {
        size_t n = (size_t)(slash - exe + 1);
        if (n + strlen("jbo-wrap.py") >= cap) return 0;
        memcpy(out, exe, n);
        strcpy(out + n, "jbo-wrap.py");
        return file_exists(out);
    }

    const char *path = getenv("PATH");
    if (!path) return 0;
    while (*path) {
        const char *end = strchr(path, PATH_SEPARATOR);
        size_t n = end ? (size_t)(end - path) : strlen(path);
        if (n + 1 + strlen("jbo-wrap.py") < cap) {
            memcpy(out, path, n);
            out[n] = DIR_SEPARATOR;
            strcpy(out + n + 1, "jbo-wrap.py");
            if (file_exists(out)) return 1;
        }
        if (!end) break;
        path = end + 1;
    }
    return 0;
}

int jbo_wrap_cmd(const char *jbo_exe, const char *project_dir, const char *output_dir) {
    char script[1024];
    if (!sibling_script(jbo_exe, script, sizeof script)) {
        snprintf(script, sizeof script, "%s", JBO_WRAP_SCRIPT_SOURCE);
    }
    if (!file_exists(script)) {
        fprintf(stderr, "Error: cannot locate jbo-wrap.py next to jbo\n");
        return 1;
    }
    const char *project = project_dir && *project_dir ? project_dir : ".";
#ifdef _WIN32
    const char *python = "python";
    const char *args[8] = {python, script, project, "--jbo-exe", jbo_exe, NULL, NULL, NULL};
    if (output_dir) { args[5] = "--output"; args[6] = output_dir; }
    intptr_t rc = _spawnvp(_P_WAIT, python, args);
    if (rc == -1) {
        perror(python);
        return 1;
    }
    return (int)rc;
#else
    char *const args_with_output[] = {"python3", script, (char *)project,
        "--jbo-exe", (char *)jbo_exe, "--output", (char *)output_dir, NULL};
    char *const args_without_output[] = {"python3", script, (char *)project,
        "--jbo-exe", (char *)jbo_exe, NULL};
    pid_t child = fork();
    if (child < 0) {
        perror("fork");
        return 1;
    }
    if (child == 0) {
        execvp("python3", output_dir ? args_with_output : args_without_output);
        perror("python3");
        _exit(127);
    }
    int status;
    if (waitpid(child, &status, 0) < 0) {
        perror("waitpid");
        return 1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
#endif
}
