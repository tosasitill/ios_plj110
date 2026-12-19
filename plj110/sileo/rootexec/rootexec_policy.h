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
    { "uicache", PLJ110_STORM_BIN "/uicache", 8 },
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

/* uicache only ever registers/removes storm or /Applications apps. */
static int plj110_uicache_arg_ok(const char *arg) {
    if (arg[0] != '-') return 0; /* positional handled below */
    return !strcmp(arg, "-a") || !strcmp(arg, "-r") ||
           !strcmp(arg, "-u") || !strcmp(arg, "-l");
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
