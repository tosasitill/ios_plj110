// SPDX-License-Identifier: MIT
// The arm64e boundary between the plugin's Rust code and the process that loads it (iOS 27 runs the
// system as arm64e; iOS 16 on D22 is arm64 and does not use this file). rustc does not emit pointer
// authentication: it calls function pointers with plain blr/br and hands out unsigned ones.
//  - Rust -> C: build/scripts/rust-pac-rewrite.py routes every blr/br Xn of the linked Rust code to
//    nmb_pac_call_xN, which strips the signature and branches. An unsigned pointer is unchanged.
//  - C -> Rust: build-native-metal.py renames the imports that take a Rust callback to the nmb_pac_*
//    wrappers, which sign the callback (IA, discriminator 0) before passing it on.
// After UniXNU AdrenoMetal bridge/RustPacBoundary.c (MIT, NativeMetal contributors), without the
// Vulkan part, which this line does not have. The symbol names are the ones the rewriter looks for.
#include <ptrauth.h>
#include <pthread.h>
#include <stdlib.h>
#include <unwind.h>
#include <mach-o/dyld.h>

#if !__has_feature(ptrauth_calls)
#error "arm64e only"
#endif

#define SIGNED(f) ptrauth_sign_unauthenticated(ptrauth_strip((void *)(f), ptrauth_key_function_pointer), ptrauth_key_function_pointer, 0)

#define CALL(n) __attribute__((naked, used, visibility("default"))) void nmb_pac_call_x##n(void) \
    { __asm__ volatile("xpaci x" #n "\n\tbr x" #n); }
CALL(0) CALL(1) CALL(2) CALL(3) CALL(4) CALL(5) CALL(6) CALL(7) CALL(8) CALL(9)
CALL(10) CALL(11) CALL(12) CALL(13) CALL(14) CALL(15) CALL(16) CALL(17) CALL(18) CALL(19)
CALL(20) CALL(21) CALL(22) CALL(23) CALL(24) CALL(25) CALL(26) CALL(27) CALL(28) CALL(29)

// Callbacks are void * here, so the compiler neither authenticates nor re-signs what Rust passed.
int nmb_pac_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *start, void *arg) {
    return pthread_create(thread, attr, (void *(*)(void *))SIGNED(start), arg);
}
int nmb_pac_pthread_key_create(pthread_key_t *key, void *destructor) {
    return pthread_key_create(key, destructor ? (void (*)(void *))SIGNED(destructor) : NULL);
}
extern void _tlv_atexit(void (*destructor)(void *), void *object);
void nmb_pac_tlv_atexit(void *destructor, void *object) {
    _tlv_atexit((void (*)(void *))SIGNED(destructor), object);
}
int nmb_pac_atexit(void *function) { return atexit((void (*)(void))SIGNED(function)); }
extern int __cxa_atexit(void (*function)(void *), void *argument, void *shared_object);
int nmb_pac_cxa_atexit(void *function, void *argument, void *shared_object) {
    return __cxa_atexit((void (*)(void *))SIGNED(function), argument, shared_object);
}
void nmb_pac_dyld_register_func_for_add_image(void *function) {
    _dyld_register_func_for_add_image((void (*)(const struct mach_header *, intptr_t))SIGNED(function));
}
_Unwind_Reason_Code nmb_pac_Unwind_Backtrace(void *trace, void *context) {
    return _Unwind_Backtrace((_Unwind_Trace_Fn)SIGNED(trace), context);
}
