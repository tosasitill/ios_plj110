/* macOS libxpc dictionaries + production 24A446 request dispatch. Only the
 * worker boundary is a test double. Never start the listener or call a board. */
#include <assert.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>
static int registered = 1, absent, truncated;
static int fixture_sysctl(const char *name, void *value, size_t *n, const void *input, size_t bytes)
{
    assert(!strcmp(name, "kern.plj110_bt_uart_sk") && !input && !bytes);
    if (absent) { errno = ENOENT; return -1; }
    assert(*n == sizeof(registered));
    memcpy(value, &registered, *n);
    if (truncated) --*n;
    return 0;
}
#define sysctlbyname fixture_sysctl
#include "PLJ110BlueTool27.c"

static int status, resume_error, sleep_error;
static unsigned waits, resumes, sleeps, cases;
int plj110_bootstrap16_wait(uint32_t seconds)
{
    assert(seconds == 5);
    ++waits;
    return status;
}
int plj110_bootstrap16_resume(void)
{
    ++resumes;
    return resume_error;
}
int plj110_bootstrap16_sleep(void)
{
    ++sleeps;
    return sleep_error;
}
void plj110_bt_note(const char *format, ...) { (void)format; }

static void check(xpc_object_t message, int expected, int script)
{
    xpc_object_t reply = xpc_dictionary_create(NULL, NULL, 0);
    assert(reply);
    assert(!plj110_bt27_script_reply(message, reply));
    assert(xpc_dictionary_get_value(reply, "result"));
    assert(xpc_dictionary_get_value(reply, "plj110_errno"));
    assert(xpc_dictionary_get_int64(reply, "result") == !!expected);
    assert(xpc_dictionary_get_int64(reply, "plj110_errno") == expected);
    if (script) {
        assert(xpc_dictionary_get_int64(reply, "manufacturer") == (expected ? -1 : 0x0046));
        assert(!strcmp(xpc_dictionary_get_string(reply, "firmware"), ""));
    }
    assert(!xpc_dictionary_get_value(reply, "btaddress"));
    xpc_release(reply);
    ++cases;
}

int main(void)
{
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
    assert(message && args);
    xpc_object_t text=xpc_string_create("boot");
    assert(plj110_bt27_script_reply(NULL,args)==EINVAL);
    assert(plj110_bt27_script_reply(message,message)==EINVAL);
    assert(plj110_bt27_script_reply(text,args)==EINVAL);
    assert(plj110_bt27_script_reply(message,text)==EINVAL);
    assert(!waits && !resumes && !sleeps);
    xpc_release(text);
    check(message, EINVAL, 0);
    xpc_dictionary_set_int64(message, "kMsgId", 0);
    check(message, EINVAL, 0);
    xpc_dictionary_set_string(message, "kMsgId", "RunCommand");
    check(message, ENOTSUP, 0);
    xpc_dictionary_set_string(message, "kMsgId", "RunBuiltinScript");
    check(message, EINVAL, 1);
    xpc_dictionary_set_string(message, "kMsgArgs", "boot");
    check(message, EINVAL, 1);
    xpc_dictionary_set_value(message, "kMsgArgs", args);
    check(message, EINVAL, 1);
    xpc_dictionary_set_bool(args, "script", true);
    check(message, EINVAL, 1);
    xpc_dictionary_set_string(args, "script", "boot extra");
    check(message, ENOTSUP, 1);
    xpc_dictionary_set_string(args, "script", "boot");
    xpc_dictionary_set_int64(args, "btaddress", 0);
    check(message, EINVAL, 1);
    assert(!waits && !resumes && !sleeps);
    xpc_dictionary_set_value(args, "btaddress", NULL);
    check(message, 0, 1);
    assert(waits == 1 && !resumes && !sleeps);
    absent = 1;
    check(message, ENOENT, 1);
    absent = 0; truncated = 1;
    check(message, EPROTO, 1);
    truncated = 0; registered = 0;
    check(message, ENXIO, 1);
    status = EHOSTDOWN;
    check(message, ENXIO, 1);
    assert(!resumes && !sleeps);
    registered = 1;
    xpc_dictionary_set_string(args, "btaddress", "01:02:03:04:05:06");
    xpc_dictionary_set_string(args, "script", "init");
    const int faults[] = { EPERM, EACCES, EIO, EPROTO, ENXIO, ETIMEDOUT, EBUSY, 10, 13 };
    for (unsigned i = 0; i < sizeof(faults)/sizeof(faults[0]); ++i) {
        status = faults[i];
        check(message, status, 1);
    }
    assert(!resumes && !sleeps);
    status = EHOSTDOWN;
    resume_error = EACCES;
    check(message, EACCES, 1);
    resume_error = 0;
    check(message, 0, 1);
    assert(resumes == 2 && !sleeps);
    unsigned before = waits;
    xpc_dictionary_set_string(args, "script", "deepsleep");
    sleep_error = EBUSY;
    check(message, EBUSY, 1);
    sleep_error = EPERM;
    check(message, EPERM, 1);
    sleep_error = 0;
    check(message, 0, 1);
    assert(sleeps == 3 && waits == before && resumes == 2);
    xpc_release(args);
    xpc_release(message);
    printf("24A446 request/reply: %u host libxpc replies + four invalid root objects; no service or device access\n", cases);
    return 0;
}
