#ifndef PLJ110_BLUETOOL27_H
#define PLJ110_BLUETOOL27_H
/* Internal components only. An authorized platform provider must establish
 * peer identity and privilege BEFORE using this function. It is not a
 * standalone service and must not be exposed through an untrusted listener. */
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <xpc/xpc.h>
#else
#include "PLJ110XPC16.h"
#endif

/* Return 0 if a reply was encoded, not if the script succeeded. The
 * authoritative script result and errno are fields of the reply object. */
int plj110_bt27_script_reply(xpc_object_t message,xpc_object_t reply);
#endif
