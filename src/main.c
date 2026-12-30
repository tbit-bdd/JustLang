#include "just.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

static void usage(const char *prog) {
    printf("Just Language v%s\n\n"
           "Usage:\n"
           "  %s                    start the interactive REPL\n"
           "  %s script.just [args] run a script (args are available as ARGS)\n"
           "  %s -e \"code\"          run a snippet\n\n"
           "Options:\n"
           "  --lenient     allow undefined variables/functions and implicit declarations\n"
           "  --version     print the version\n"
           "  -h, --help    show this help\n", just_version(), prog, prog, prog);
}

/* count unbalanced brackets so the REPL can continue multi-line input */
static int open_depth(const char *s) {
    int d = 0; char q = 0;
    for (; *s; s++) {
        if (q) { if (*s == '\\' && s[1]) s++; else if (*s == q) q = 0; continue; }
        if (*s == '"' || *s == '\'' || *s == '`') q = *s;
        else if (*s == '/' && s[1] == '/') { while (*s && *s != '\n') s++; if (!*s) break; }
        else if (*s == '{' || *s == '(' || *s == '[') d++;
        else if (*s == '}' || *s == ')' || *s == ']') d--;
    }
    return d;
}

static void repl(JustState *j) {
    printf("Just Language v%s  (type 'exit' to quit)\n", just_version());
    size_t cap = 4096, len = 0;
    char *buf = (char*)malloc(cap), line[4096];
    buf[0] = 0;
    for (;;) {
        printf(len ? ".. " : "> ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) break;
        if (!len) {
            line[strcspn(line, "\r\n")] = 0;
            if (!strcmp(line, "exit") || !strcmp(line, "quit") || !strcmp(line, "q")) break;
            strcat(line, "\n");
        }
        size_t ll = strlen(line);
        if (len + ll + 1 > cap) { cap = (len + ll + 1) * 2; buf = (char*)realloc(buf, cap); }
        memcpy(buf + len, line, ll + 1); len += ll;
        if (open_depth(buf) > 0) continue;
        if (strspn(buf, " \t\r\n") != len) {
            Value *r = just_eval(j, buf);
            if (r && r->type != TYPE_NULL) {
                char *s = just_to_string(j, r);
                if (s) { printf("%s\n", s); free(s); }
            }
        }
        len = 0; buf[0] = 0;
    }
    free(buf);
}

#define BIG_STACK ((size_t)256 * 1024 * 1024)
typedef struct { int argc; char **argv; int rc; } MainArgs;

static int real_main(int argc, char *argv[]) {
    bool lenient = false;
    const char *script = NULL, *snippet = NULL;
    int first_arg = argc;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--lenient")) lenient = true;
        else if (!strcmp(argv[i], "--version")) { printf("Just Language v%s\n", just_version()); return 0; }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "-e") && i + 1 < argc) { snippet = argv[++i]; first_arg = i + 1; break; }
        else { script = argv[i]; first_arg = i + 1; break; }
    }
    JustState *j = just_init();
    if (!j) { fprintf(stderr, "FATAL: Failed to initialize Just interpreter\n"); return 1; }
    if (lenient) just_set_strict(j, false);
    just_set_stack_limit(j, BIG_STACK - 8 * 1024 * 1024);
    just_set_max_call_depth(j, 100000);
    just_set_args(j, argc - first_arg, argv + first_arg);
    int rc = 0;
    if (snippet) { just_eval(j, snippet); rc = just_had_error(j) ? 1 : 0; }
    else if (script) { just_eval_file(j, script); rc = just_had_error(j) ? 1 : 0; }
    else repl(j);
    just_destroy(j);
    return rc;
}

/* The interpreter recurses on the C stack, so run it on a thread with a large stack:
   scripts then get deep recursion (100000 calls) instead of the 1000-call default. */
#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID p) { MainArgs *a = (MainArgs*)p; a->rc = real_main(a->argc, a->argv); return 0; }
int main(int argc, char *argv[]) {
    MainArgs a = { argc, argv, 0 };
    HANDLE h = CreateThread(NULL, BIG_STACK, thread_main, &a, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) return real_main(argc, argv);
    WaitForSingleObject(h, INFINITE);
    return a.rc;
}
#else
static void* thread_main(void *p) { MainArgs *a = (MainArgs*)p; a->rc = real_main(a->argc, a->argv); return NULL; }
int main(int argc, char *argv[]) {
    MainArgs a = { argc, argv, 0 };
    pthread_attr_t at; pthread_t th;
    pthread_attr_init(&at);
    if (pthread_attr_setstacksize(&at, BIG_STACK) != 0 || pthread_create(&th, &at, thread_main, &a) != 0)
        return real_main(argc, argv);
    pthread_join(th, NULL);
    return a.rc;
}
#endif
