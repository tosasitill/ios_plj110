/* plj110-rootexec policy: pure validation logic shared by the helper, the
 * SileoRootWrapper forwarder and the host unit tests. No platform calls.
 *
 * A request is (verb, argv). The verb selects one fixed binary under the
 * storm prefix; argv is passed to execve verbatim after validation. There
 * is no shell anywhere in the chain, so metacharacters are inert data --
 * the rules below exist to stop *semantic* escapes: options that would
 * redirect dpkg/apt outside the storm prefix or run attacker-chosen code.
 */
#ifndef PLJ110_ROOTEXEC_POLICY_H
#define PLJ110_ROOTEXEC_POLICY_H

#include <string.h>

#define PLJ110_STORM_BIN "/var/storm/usr/bin"

typedef enum {
    PLJ110_ALLOW = 0,
    PLJ110_DENY_VERB,      /* verb not in the fixed set */
    PLJ110_DENY_ARGC,      /* too many / too few arguments */
    PLJ110_DENY_ARG,       /* an argument is on the verb's deny list */
    PLJ110_DENY_PATH       /* a path argument escapes its allowed root */
} plj110_decision;

typedef struct {
    const char *verb;
    const char *binary;      /* absolute path that will be execve'd */
    int max_args;            /* max arguments after the verb */
} plj110_verb_rule;

static const plj110_verb_rule PLJ110_VERBS[] = {
    { "dpkg",    PLJ110_STORM_BIN "/dpkg",    16 },
    { "apt-get", PLJ110_STORM_BIN "/apt-get", 16 },
    { "dpkg-deb", PLJ110_STORM_BIN "/dpkg-deb", 16 },
    { "apt-mark", PLJ110_STORM_BIN "/apt-mark", 8 },
    { "uicache", PLJ110_STORM_BIN "/uicache", 8 },
    /* Coreutils verbs Sileo 2.5.1 spawnAsRoot actually calls (RepoManager
     * mkdir/chown/chmod/cp, RootWrapper rm/mv/ln, Featured whoami,
     * Downloads sync). Path arguments are confined below; sbreload /
     * ldrestart / launchctl are deliberately absent (no such storm
     * binaries, and reboot control is not Sileo's to have here). */
    { "rm",      PLJ110_STORM_BIN "/rm",      8 },
    { "mv",      PLJ110_STORM_BIN "/mv",      8 },
    { "cp",      PLJ110_STORM_BIN "/cp",      8 },
    { "ln",      PLJ110_STORM_BIN "/ln",      8 },
    { "mkdir",   PLJ110_STORM_BIN "/mkdir",   8 },
    { "chmod",   PLJ110_STORM_BIN "/chmod",   8 },
    { "chown",   PLJ110_STORM_BIN "/chown",   8 },
    { "whoami",  PLJ110_STORM_BIN "/whoami",  0 },
    { "sync",    PLJ110_STORM_BIN "/sync",    0 },
};

static int plj110_starts_with(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* Options that relocate state or execute arbitrary code; denied as whole
 * arguments or as --opt=value prefixes. Shared by dpkg and apt-get. */
static const char *const PLJ110_DENY_EXACT[] = {
    "--force-all", "--force-confnew", "--force-confmiss",
};
static const char *const PLJ110_DENY_PREFIX[] = {
    "--root", "--admindir", "--instdir", "--log", "--status-fd",
    "--status-logger", "--preinvoke", "--postinvoke",
    "-o", "--option", "-c", "--config-file",
    "--print-foreign-architectures",
};

static int plj110_arg_denied(const char *arg) {
    unsigned i;
    for (i = 0; i < sizeof(PLJ110_DENY_EXACT) / sizeof(PLJ110_DENY_EXACT[0]); i++)
        if (!strcmp(arg, PLJ110_DENY_EXACT[i])) return 1;
    for (i = 0; i < sizeof(PLJ110_DENY_PREFIX) / sizeof(PLJ110_DENY_PREFIX[0]); i++) {
        const char *p = PLJ110_DENY_PREFIX[i];
        if (!strcmp(arg, p)) return 1;
        if (plj110_starts_with(arg, p) && arg[strlen(p)] == '=') return 1;
    }
    /* dpkg/apt hooks and script shells arrive via config too; the config
     * files themselves live under the prefix and are root-owned, so the
     * remaining lever is a *.deb path: it must be a plain file path with
     * no option-looking leading dash (already covered) -- nothing to do. */
    return 0;
}

/* uicache only ever registers/removes storm or /Applications apps.
 * -p <path> is Sileo 2.5.1's spelling (APTWrapper, Downloads); the path
 * operand still has to pass the root check below. */
static int plj110_uicache_arg_ok(const char *arg) {
    if (arg[0] != '-') return 0; /* positional handled below */
    return !strcmp(arg, "-a") || !strcmp(arg, "-r") ||
           !strcmp(arg, "-u") || !strcmp(arg, "-l") ||
           !strcmp(arg, "-p");
}

/* File-verb path confinement: absolute paths only, under the storm
 * prefix, /Applications, the storm Data tree, or an app data container
 * (Sileo cp's a sources file out of its own container tmp). No ".."
 * component anywhere, and never a bare root. */
static int plj110_file_path_ok(const char *arg) {
    static const char *const roots[] = {
        "/var/storm/", "/private/var/storm/",
        "/Applications/",
        "/private/var/mobile/Library/PLJ110Storm/",
        "/private/var/mobile/Containers/Data/Application/",
        "/private/var/cache/apt/",
    };
    unsigned i;
    if (arg[0] != '/') return 0;
    if (strstr(arg, "/../")) return 0;
    if (strlen(arg) >= 3 && !strcmp(arg + strlen(arg) - 3, "/..")) return 0;
    for (i = 0; i < sizeof(roots) / sizeof(roots[0]); i++)
        if (plj110_starts_with(arg, roots[i]) && arg[strlen(roots[i])]) return 1;
    return 0;
}

static int plj110_is_file_verb(const char *verb) {
    return !strcmp(verb, "rm") || !strcmp(verb, "mv") || !strcmp(verb, "cp") ||
           !strcmp(verb, "ln") || !strcmp(verb, "mkdir") ||
           !strcmp(verb, "chmod") || !strcmp(verb, "chown");
}

/* Non-path operands: fixed flags, octal modes, owner specs. Anything
 * else (relative paths, --target-directory, -t, ...) is denied. */
static int plj110_file_arg_ok(const char *verb, const char *arg) {
    static const char *const flags[] = {
        "-f", "-rf", "-fr", "-r", "-R", "-p", "-s", "-sf", "-a",
        "--reflink=never", "--",
    };
    unsigned i;
    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++)
        if (!strcmp(arg, flags[i])) return 1;
    if (!strcmp(verb, "chmod")) {           /* octal mode, e.g. 0755 */
        const char *c = arg;
        if (!*c) return 0;
        unsigned mode = 0;
        while (*c) { if (*c < '0' || *c > '7') return 0; mode = mode * 8 + (unsigned)(*c - '0'); c++; }
        return strlen(arg) <= 5 && !(mode & 07000); /* no setuid/setgid/sticky */
    }
    if (!strcmp(verb, "chown"))
        return !strcmp(arg, "root:wheel") || !strcmp(arg, "mobile:mobile") ||
               !strcmp(arg, "root:admin") || !strcmp(arg, "root") ||
               !strcmp(arg, "mobile");
    return 0;
}

static plj110_decision plj110_validate(const char *verb, int argc, char *const argv[],
                               const plj110_verb_rule **rule_out) {
    unsigned i;
    const plj110_verb_rule *rule = NULL;
    for (i = 0; i < sizeof(PLJ110_VERBS) / sizeof(PLJ110_VERBS[0]); i++)
        if (!strcmp(verb, PLJ110_VERBS[i].verb)) rule = &PLJ110_VERBS[i];
    if (!rule) return PLJ110_DENY_VERB;
    if (argc < 0 || argc > rule->max_args) return PLJ110_DENY_ARGC;
    for (i = 0; i < (unsigned)argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(rule->verb, "uicache")) {
            if (arg[0] == '-') {
                if (!plj110_uicache_arg_ok(arg)) return PLJ110_DENY_ARG;
            } else if (!plj110_starts_with(arg, "/var/storm/Applications/") &&
                       !plj110_starts_with(arg, "/Applications/")) {
                return PLJ110_DENY_PATH;
            }
        } else if (plj110_is_file_verb(rule->verb)) {
            if (arg[0] == '/') {
                if (!plj110_file_path_ok(arg)) return PLJ110_DENY_PATH;
            } else if (!plj110_file_arg_ok(rule->verb, arg)) {
                return PLJ110_DENY_ARG;
            }
        } else if (!strcmp(rule->verb, "apt-mark")) {
            /* hold/unhold/showhold + package names only */
            if (arg[0] == '-' || strchr(arg, '/')) return PLJ110_DENY_ARG;
        } else {
            if (arg[0] == '-' && plj110_arg_denied(arg)) return PLJ110_DENY_ARG;
            if (strstr(arg, "..") && strchr(arg, '/')) {
                /* a .deb operand may live anywhere readable, but never
                 * resolve through the prefix's parents */
                if (plj110_starts_with(arg, "/var/storm/")) return PLJ110_DENY_PATH;
            }
        }
    }
    if (rule_out) *rule_out = rule;
    return PLJ110_ALLOW;
}

#endif
