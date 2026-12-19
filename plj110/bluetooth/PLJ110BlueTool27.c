/* 24A446 PLJ110 board bootstrap provider, NOT a bluetoothd or firmware shim.
 * See README for original jobs, wire types, ownership and verification limits.
 * The kernel owns the complete vendor session including FC1A. HCI, keys,
 * discovery, connection and audio remain with the system stack.
 * This object provides no listener, Mach service or executable entry point.
 * Any official integration must authenticate and authorize the caller first. */
#include "PLJ110Bootstrap16.h"
#include "PLJ110BlueTool27.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>
#include <TargetConditionals.h>
#if !TARGET_OS_OSX
/* Minimal C declarations shared with the 16 adapter, not its image bindings. */
extern const struct _xpc_type_s _xpc_type_string;
#define XPC_TYPE_STRING (&_xpc_type_string)
#endif

static const char *string_field(xpc_object_t dict, const char *key)
{
    xpc_object_t value = xpc_dictionary_get_value(dict, key);
    return value && xpc_get_type(value) == XPC_TYPE_STRING ?
        xpc_dictionary_get_string(dict, key) : NULL;
}

/* Reject the legacy, tty-only kernel even if its firmware is fully ready. */
static int require_uart_sk(void)
{
    int registered=0;
    size_t n=sizeof(registered);
    if (sysctlbyname("kern.plj110_bt_uart_sk", &registered, &n, NULL, 0)) return errno;
    if (n != sizeof(registered)) return EPROTO;
    return registered == 1 ? 0 : ENXIO;
}

/* No arbitrary script, controller command or device-address write. The
 * optional btaddress string is metadata: the board already used its own
 * immutable address, which also feeds the D93 ADT. Never log the value. */
static int run_script(xpc_object_t args, const char **operation)
{
    if (!args || xpc_get_type(args) != XPC_TYPE_DICTIONARY) return EINVAL;
    if (xpc_dictionary_get_value(args, "btaddress") && !string_field(args, "btaddress"))
        return EINVAL;
    const char *script = string_field(args, "script");
    if (!script) return EINVAL;
    if (!strcmp(script, "deepsleep")) {
        *operation = "deepsleep";
        /* Even an idempotent sleep must read back ASLEEP and EHOSTDOWN. */
        int error = require_uart_sk();
        return error ? error : plj110_bootstrap16_sleep();
    }
    if (strcmp(script, "boot") && strcmp(script, "init")) return ENOTSUP;
    *operation = script;
    /* First wait for the existing worker. Cold boot never races a redundant
     * power write. Only a sleeping board needs an explicit, verified wake. */
    int error = plj110_bootstrap16_wait(5);
    if (error && error != EHOSTDOWN) return error;
    int sk_error = require_uart_sk();
    if (sk_error) return sk_error;
    return error == EHOSTDOWN ? plj110_bootstrap16_resume() : 0;
}

int plj110_bt27_script_reply(xpc_object_t message, xpc_object_t reply)
{
    if(!message || !reply || xpc_get_type(message)!=XPC_TYPE_DICTIONARY ||
       xpc_get_type(reply)!=XPC_TYPE_DICTIONARY || message==reply) return EINVAL;
    const char *id = string_field(message, "kMsgId");
    const char *operation = "unsupported";
    int error = id ? ENOTSUP : EINVAL;
    if (id && !strcmp(id, "RunBuiltinScript")) {
        error = run_script(xpc_dictionary_get_value(message, "kMsgArgs"), &operation);
        /* The 24A446 callback formats firmware as a C string even when it
         * has no value. On success report the real MT6653 Bluetooth SIG
         * company code (0x0046, MediaTek; see check_ios27_vendor_path.py) so
         * Stack.VSC does not truncate -1 to 65535 ("Invalid chipset 65535");
         * PLJ110Vendor27 keeps object+0x350=0 (THIRD_PARTY_DONGLE) so no Broadcom
         * VSCs are issued. Keep -1 on error. */
        xpc_dictionary_set_string(reply, "firmware", "");
        xpc_dictionary_set_int64(reply, "manufacturer", error ? -1 : 0x0046);
    } else if (id && !strcmp(id, "RunCommand")) {
        xpc_dictionary_set_string(reply, "output", "Unsupported controller command");
    }
    /* 10 and 13 are special script outcomes in 24A446. Never pass errno
     * through that namespace, and never turn a denied request into success. */
    xpc_dictionary_set_int64(reply, "result", error ? 1 : 0);
    xpc_dictionary_set_int64(reply, "plj110_errno", error);
    plj110_bt_note("PLJ110 BlueTool27: script=%s errno=%d\n", operation, error);
    return 0;
}
