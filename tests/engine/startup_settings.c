#define _DARWIN_C_SOURCE
/* Strict startup validation is repeatable and precedes profile/key/log IO. */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "harness.h"
#include <zebkit/zebkit.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <ftw.h>
#endif

static int evaluated;
/* The directory made here when the suite gave none, removed at the end. */
static char made[PATH_MAX];
static void result(zebkit_view *view, const char *json, const char *error, void *data) {
    (void)view; (void)data;
    check(!error && json && strcmp(json, "[\"Zebkit Startup Settings\",\"function\",\"function\"]") == 0,
          "a page sees the API's user agent, custom args, and opt-in chromeRuntime", json);
    evaluated = 1;
}

#ifndef _WIN32
static int remove_one(const char *path, const struct stat *info, int kind, struct FTW *walk) {
    (void)info; (void)kind; (void)walk;
    return remove(path);
}
#endif
static void remove_made(void) {
    if (!*made)
        return;
#ifdef _WIN32
    /* The path with Windows' separators, not rmdir's switches. */
    char path[PATH_MAX], command[PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s", made);
    for (char *c = path; *c; ++c)
        if (*c == '/')
            *c = '\\';
    snprintf(command, sizeof(command), "rmdir /s /q \"%s\"", path);
    if (system(command) != 0)
        fprintf(stderr, "could not remove %s\n", made);
#else
    nftw(made, remove_one, 16, FTW_DEPTH | FTW_PHYS);
#endif
}

int main(int argc, char **argv) {
    const char *invalid[] = {
        "[]", "{", "{\"unknown\":true}", "{\"headless\":\"yes\"}",
        "{\"profileDirectory\":\"relative\"}", "{\"gpu\":\"fast\"}",
        "{\"logging\":{\"destination\":\"none\",\"path\":\"/tmp/no.log\"}}",
        "{\"logging\":{\"destination\":\"file\"}}",
        "{\"logging\":{\"destination\":\"stderr\",\"level\":8}}",
        "{\"cookies\":{\"storage\":\"unknown\"}}",
        "{\"cookies\":{\"storage\":\"os\",\"keyDirectory\":\"/tmp/key\"}}",
        "{\"userAgent\":\"bad\\u0000value\"}",
        "{\"applicationIntegration\":1}", "{\"sandbox\":null}",
        "{\"args\":\"--headless\"}", "{\"args\":[\"\"]}", "{\"args\":[123]}",
        "{\"args\":[\"bad\\u0000arg\"]}", "{\"ignoreDefaultArgs\":\"--enable-logging\"}",
        "{\"ignoreDefaultArgs\":[\"\"]}", "{\"ignoreDefaultArgs\":[1]}",
        "{\"chromeRuntime\":\"yes\"}", "{\"userAgentMetadata\":123}",
        "{\"userAgentMetadata\":{\"unknown\":true}}",
        "{\"userAgentMetadata\":{\"brand\":\"\"}}",
        "{\"userAgentMetadata\":{\"brands\":[{\"brand\":\"Ok\"}]}}"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char *error = NULL;
        int code = zebkit_init_with_settings(argc, argv, invalid[i], &error);
        check(code != 0 && error && *error, "invalid settings fail with an explanation without consuming startup", NULL);
        zebkit_free(error);
    }
#ifdef _WIN32
    char temporary[MAX_PATH + 32];
    snprintf(temporary, sizeof(temporary), "%s\\zebkit-settings-XXXXXX", getenv("TEMP"));
    /* These paths go in JSON. */
    for (char *c = temporary; *c; ++c)
        if (*c == '\\')
            *c = '/';
#else
    char temporary[] = "/tmp/zebkit-settings-XXXXXX";
#endif
    const char *root = getenv("ZEBKIT_TEST_SETTINGS_DIR");
    if (!root) {
        root = mkdtemp(temporary);
        if (root) {
            snprintf(made, sizeof(made), "%s", root);
            atexit(remove_made);
        }
    }
    if (!root)
        return 1;
    char profile[PATH_MAX], keys[PATH_MAX], config[PATH_MAX * 3];
    snprintf(profile, sizeof(profile), "%s/profile", root);
    snprintf(keys, sizeof(keys), "%s/keys", root);
    snprintf(config, sizeof(config),
             "{\"profileDirectory\":\"%s\",\"cookies\":{\"storage\":\"file\",\"keyDirectory\":\"%s\"},\"bad\":true}", profile, keys);
    char *error = NULL;
    check(zebkit_init_with_settings(argc, argv, config, &error) != 0,
          "a late unknown field rejects the whole configuration", NULL);
    zebkit_free(error);
    check(access(profile, F_OK) != 0 && access(keys, F_OK) != 0,
          "invalid settings create neither the profile nor the key directory", NULL);
    snprintf(config, sizeof(config),
             "{\"profileDirectory\":\"%s\",\"userAgent\":\"Zebkit Startup Settings\","
             "\"userAgentMetadata\":{\"brand\":\"ZebkitEmbedder\"},"
             "\"cookies\":{\"storage\":\"file\",\"keyDirectory\":\"%s\",\"thirdParty\":false},"
             "\"logging\":{\"destination\":\"none\"},\"gpu\":\"disabled\","
             "\"headless\":true,\"sandbox\":false,\"applicationIntegration\":false,"
             "\"chromeRuntime\":true,\"args\":[\"--js-flags=--expose-gc\"],"
             "\"ignoreDefaultArgs\":[\"--disable-features=FedCm\"]}", profile, keys);
    error = NULL;
    int code = zebkit_init_with_settings(argc, argv, config, &error);
    check(code == 0 && !error, "valid settings start the engine after validation failures", NULL);
    zebkit_free(error);
    if (code)
        return 1;
    check(zebkit_is_headless(), "headless is selected through the API", NULL);
    check(access(profile, F_OK) == 0 && access(keys, F_OK) == 0,
          "profile and file-cookie key locations come from the API", NULL);
    zebkit_view *view = zebkit_view_new(NULL, 320, 200);
    zebkit_view_evaluate(view, "[navigator.userAgent, typeof gc, typeof chrome.runtime.connect]", result, NULL);
    WAIT(evaluated, 10);
    check(evaluated, "the configured engine drives a real page", NULL);
    check(zebkit_shutdown(), "configured startup shuts down normally", NULL);
    return summary();
}
