/* zebkit-run: open each URL given in a view, and run until killed or until
 * the last of them is closed. Chromium's switches are passed through, so
 *
 *     zebkit-run --no-sandbox --remote-debugging-port=9222 https://example.com/
 *
 * opens a page and serves CDP, and
 *
 *     zebkit-run --headless --playwright-port=0
 *
 * serves Playwright's own protocol (<zebkit/automation.h>), printing
 * "Playwright listening on ws://..." to stderr. Serving it, the engine gets the
 * switches Playwright launches Chromium with (chromiumSwitches.ts and
 * chromium.ts of the pinned release: no back-forward cache, no popup blocker,
 * no third-party storage partitioning, third-party cookies as Chrome has
 * them, a desktop pointer and no scrollbars when headless, ...), so that a page behaves as under Playwright's own
 * server; the switches given after them win. The scripts use it to load
 * pages in a package (scripts/bench.sh, scripts/engine-test.sh,
 * scripts/automation-bench.sh, scripts/playwright-suite.sh).
 *
 * Built with ZEBKIT_WIN_SANDBOX on Windows (and zebkit_sandbox.lib, as the
 * release archive's is), it is the engine's sandboxed children too
 * (<zebkit/win_sandbox.h>); without, it runs there only with --no-sandbox. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zebkit/automation.h>
#include <zebkit/zebkit.h>
#if defined(_WIN32) && defined(ZEBKIT_WIN_SANDBOX)
#include <zebkit/win_sandbox.h>
#endif

static int url_count;
static char **urls;
static int open_views;
static int playwright_port = -1;

static void closed(zebkit_view *view, void *data) {
    (void)view, (void)data;
    if (--open_views == 0)
        zebkit_quit();
}

static void open_view(const char *url) {
    zebkit_view *view = zebkit_view_new(url, 0, 0);
    if (view) {
        ++open_views;
        zebkit_view_on_close(view, closed, NULL);
    }
}

static void listening(const char *url, const char *error, void *data) {
    (void)data;
    if (url)
        fprintf(stderr, "Playwright listening on %s\n", url);
    else
        fprintf(stderr, "zebkit-run: %s\n", error);
}

static int no_startup_window;

static void ready(void *data) {
    (void)data;
    if (playwright_port >= 0) {
        /* The client opens its own pages: no window of zebkit-run's either. */
        zebkit_automation_listen(playwright_port, listening, NULL);
        ++open_views;
        return;
    }
    if (no_startup_window) {
        /* A browser launched by a CDP client over its pipe, as Chrome is by
         * Playwright: no window until it asks, and it ends with Browser.close. */
        ++open_views;
        return;
    }
    if (url_count == 0)
        open_view("about:blank");
    for (int i = 0; i < url_count; ++i)
        open_view(urls[i]);
}

/* Playwright's chromiumSwitches() that the content layer knows, and what
 * chromium.ts adds for a headless browser. */
static const char *const playwright_switches[] = {
    "--disable-back-forward-cache",
    "--disable-background-timer-throttling",
    "--disable-backgrounding-occluded-windows",
    "--disable-renderer-backgrounding",
    "--disable-ipc-flooding-protection",
    "--disable-hang-monitor",
    "--disable-popup-blocking",
    "--disable-prompt-on-repost",
    "--allow-pre-commit-input",
    "--force-color-profile=srgb",
    "--export-tagged-pdf",
    /* chromium.ts's: WebGL on SwiftShader where the GPU is not usable. */
    "--enable-unsafe-swiftshader",
    /* Chrome's default, which zebkit's is not: third-party cookies sent. */
    "--zebkit-allow-third-party-cookies",
    "--disable-features=AvoidUnnecessaryBeforeUnloadCheckSync,PaintHolding,"
    "ThirdPartyStoragePartitioning,BlockOriginHeaderModificationOnRedirect,"
    "AvoidCorsURLLoaderRestartOnRedirect,HttpsUpgrades",
};
static const char *const playwright_headless_switches[] = {
    "--hide-scrollbars",
    "--mute-audio",
    "--blink-settings=primaryHoverType=2,availableHoverTypes=2,primaryPointerType=4,availablePointerTypes=4",
};

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static int ignore_playwright_switch(const char *flag, int ignore_all,
                                    const char *ignore_list) {
    if (ignore_all)
        return 1;
    if (!ignore_list || !*ignore_list)
        return 0;
    const char *flag_name = flag;
    if (flag_name[0] == '-' && flag_name[1] == '-')
        flag_name += 2;
    else if (flag_name[0] == '-')
        flag_name += 1;
    const char *flag_eq = strchr(flag_name, '=');
    size_t flag_name_len = flag_eq ? (size_t)(flag_eq - flag_name) : strlen(flag_name);
    const char *p = ignore_list;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        const char *item = p;
        while (len > 0 && (*item == ' ' || *item == '\t')) { ++item; --len; }
        while (len > 0 && (item[len - 1] == ' ' || item[len - 1] == '\t')) { --len; }
        if (len >= 2 && item[0] == '-' && item[1] == '-') { item += 2; len -= 2; }
        else if (len >= 1 && item[0] == '-') { item += 1; len -= 1; }
        if (len > 0) {
            if ((len == strlen(flag_name) && strncmp(item, flag_name, len) == 0) ||
                (!memchr(item, '=', len) && len == flag_name_len &&
                 strncmp(item, flag_name, len) == 0))
                return 1;
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    return 0;
}

static int launch(int argc, char **argv) {
    char **found = urls;
    int headless = 0;
    int after_separator = 0;
    int ignore_all_defaults = 0;
    const char *ignore_defaults_list = NULL;
    for (int i = 1; i < argc; ++i) {
        if (after_separator) {
            found[url_count++] = argv[i];
            continue;
        }
        if (strcmp(argv[i], "--") == 0)
            after_separator = 1;
        else if (strncmp(argv[i], "--playwright-port=", 18) == 0)
            playwright_port = atoi(argv[i] + 18);
        else if (strcmp(argv[i], "--headless") == 0 || strncmp(argv[i], "--headless=", 11) == 0)
            headless = 1;
        else if (strcmp(argv[i], "--no-startup-window") == 0)
            no_startup_window = 1;
        else if (strcmp(argv[i], "--zebkit-ignore-default-args") == 0)
            ignore_all_defaults = 1;
        else if (strncmp(argv[i], "--zebkit-ignore-default-args=", 29) == 0)
            ignore_defaults_list = argv[i] + 29;
        else if (argv[i][0] != '-')
            found[url_count++] = argv[i];
    }
    if (playwright_port < 0) {
        /* Served over a pipe, the client launched it: its Browser.close ends it. */
        int pipe = 0;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--") == 0)
                break;
            pipe |= strcmp(argv[i], "--remote-debugging-pipe") == 0;
        }
        if (!pipe)
            return zebkit_main(argc, argv, ready, NULL);
        char **with = malloc(sizeof(char *) * (size_t)(argc + 2));
        if (!with)
            return 1;
        int count = 0;
        int inserted = 0;
        for (int i = 0; i < argc; ++i) {
            if (!inserted && i > 0 && strcmp(argv[i], "--") == 0) {
                with[count++] = "--zebkit-quit-on-browser-close";
                inserted = 1;
            }
            with[count++] = argv[i];
        }
        if (!inserted)
            with[count++] = "--zebkit-quit-on-browser-close";
        with[count] = NULL;
        int result = zebkit_main(count, with, ready, NULL);
        free(with);
        return result;
    }
    /* The program's name, Playwright's switches, then the caller's. */
    char **with = malloc(sizeof(char *) * (size_t)(argc + COUNT(playwright_switches) +
                                                    COUNT(playwright_headless_switches) + 1));
    if (!with)
        return 1;
    int count = 0;
    with[count++] = argv[0];
    for (int i = 0; i < COUNT(playwright_switches); ++i) {
        if (!ignore_playwright_switch(playwright_switches[i], ignore_all_defaults,
                                      ignore_defaults_list))
            with[count++] = (char *)playwright_switches[i];
    }
    for (int i = 0; headless && i < COUNT(playwright_headless_switches); ++i) {
        if (!ignore_playwright_switch(playwright_headless_switches[i], ignore_all_defaults,
                                      ignore_defaults_list))
            with[count++] = (char *)playwright_headless_switches[i];
    }
    for (int i = 1; i < argc; ++i)
        with[count++] = argv[i];
    with[count] = NULL;
    int result = zebkit_main(count, with, ready, NULL);
    free(with);
    return result;
}

int main(int argc, char **argv) {
#if defined(_WIN32) && defined(ZEBKIT_WIN_SANDBOX)
    int child_code;
    if (zebkit_win_startup(&child_code))
        return child_code;
#endif
    static const char *const options[] = {
        "--settings", "--preload", "--hook", "--hook-log", "--hook-replay", "--hook-native",
        "--hook-ui", "--dump-idl-catalog", "--hook-idl-all",
    };
    /* Track rewritten strings separately because --hook path consumes two arguments. */
    char **args = calloc((size_t)argc + 1, sizeof(*args));
    char **owned = calloc((size_t)argc + 1, sizeof(*owned));
    urls = calloc((size_t)argc + 1, sizeof(*urls));
    int result = 1, count = 0, parsing = 1;
    if (!args || !owned || !urls)
        goto done;
    for (int i = 0; i < argc; ++i) {
        const char *arg = argv[i];
        args[count] = argv[i];
        if (!strcmp(arg, "--"))
            parsing = 0;
        for (int j = 0; parsing && i && j < COUNT(options); ++j) {
            size_t n = strlen(options[j]);
            if (strncmp(arg, options[j], n) || (arg[n] && arg[n] != '='))
                continue;
            const char *suffix = "";
            if (!arg[n] && strcmp(arg, "--hook-ui") && strcmp(arg, "--dump-idl-catalog") &&
                strcmp(arg, "--hook-idl-all")) {
                if (i + 1 == argc || !strncmp(argv[i + 1], "--", 2)) {
                    fprintf(stderr, "zebkit-run: %s needs a value\n", arg);
                    goto done;
                }
                suffix = argv[++i];
            }
            size_t size = strlen(arg) + strlen(suffix) + sizeof("zebkit-run-=");
            owned[count] = malloc(size);
            if (!owned[count])
                goto done;
            snprintf(owned[count], size, "--zebkit-run-%s%s%s", arg + 2, *suffix ? "=" : "", suffix);
            args[count] = owned[count];
            break;
        }
        ++count;
    }
    result = launch(count, args);
done:
    for (int i = 0; i < count; ++i)
        free(owned[i]);
    free(owned);
    free(args);
    free(urls);
    return result;
}
