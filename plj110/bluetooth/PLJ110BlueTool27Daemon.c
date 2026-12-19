#include "PLJ110BlueTool27.h"
#include "PLJ110Bootstrap16.h"
#include <TargetConditionals.h>
#include <dispatch/dispatch.h>
#include <string.h>
#include <unistd.h>

#if !TARGET_OS_OSX
extern uid_t xpc_connection_get_euid(xpc_connection_t);
extern void xpc_connection_cancel(xpc_connection_t);
extern int64_t xpc_dictionary_get_int64(xpc_object_t, const char *);
#endif

static void handle_message(xpc_connection_t peer, xpc_object_t event)
{
    if (xpc_get_type(event) != XPC_TYPE_DICTIONARY) {
        return;
    }
    xpc_object_t reply = xpc_dictionary_create_reply(event);
    if (!reply) {
        return;
    }
    if (plj110_bt27_script_reply(event, reply) == 0) {
        static unsigned int fail_streak = 0;
        if (xpc_dictionary_get_int64(reply, "plj110_errno") != 0) {
            if (++fail_streak >= 3) {
                /* Avoid turning a latched kernel UART error (e.g. EOVERFLOW=84)
                 * into a ~90 Hz bluetoothd/BlueTool retry & unified-log storm. */
                sleep(fail_streak < 10 ? 1 : 5);
            }
        } else {
            fail_streak = 0;
        }
        xpc_connection_send_message(peer, reply);
    }
    xpc_release(reply);
}

int main(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "-R") != 0 || geteuid() != 501) {
        return 2;
    }
    dispatch_queue_t queue = dispatch_queue_create("org.plj110.bluetooth.bootstrap27",
        DISPATCH_QUEUE_SERIAL);
    if (!queue) {
        return 1;
    }
    xpc_connection_t listener = xpc_connection_create_mach_service("com.apple.BlueTool",
        queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) {
        return 1;
    }
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
            return;
        }
        xpc_connection_t connection = (xpc_connection_t)peer;
        if (xpc_connection_get_euid(connection) != 501) {
            xpc_connection_cancel(connection);
            return;
        }
        xpc_connection_set_target_queue(connection, queue);
        xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
            handle_message(connection, event);
        });
        xpc_connection_resume(connection);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}
