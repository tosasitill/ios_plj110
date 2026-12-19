// SPDX-License-Identifier: MIT
#pragma once
#include <mach-o/loader.h>
#include <stdbool.h>
#include <string.h>

/*
 * A layout selector only. Neither a process name nor a Mach-O UUID is
 * an authority check. The platform must authenticate and load the package
 * before this code is reached. Never read an image path from disk here.
 */
static inline bool plj110_camera27_layout_matches(const struct mach_header_64 *header,
                                               const void *load_commands, size_t bytes)
{
    static const unsigned char expected_uuid[16] = {
        0x99,0x5f,0xc2,0x2b,0x41,0xbd,0x37,0xb4,0x81,0x2f,0x26,0x86,0xb8,0x1c,0x26,0x94
    };
    // Bound the work on every rejection path. No first-match early success:
    // a duplicate UUID or malformed later command invalidates the receipt.
    if (!header || !load_commands || header->magic != MH_MAGIC_64 || !header->ncmds ||
        header->sizeofcmds != bytes || bytes > 256*1024 ||
        header->ncmds > bytes / sizeof(struct load_command))
        return false;
    const unsigned char *cursor = load_commands;
    bool seen = false, matched = false;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        struct load_command command;
        if (bytes < sizeof(command)) return false;
        memcpy(&command,cursor,sizeof(command));
        if (command.cmdsize < sizeof(command) || command.cmdsize > bytes || (command.cmdsize & 7))
            return false;
        if (command.cmd == LC_UUID) {
            struct uuid_command uuid;
            if (seen || command.cmdsize != sizeof(uuid)) return false;
            memcpy(&uuid,cursor,sizeof(uuid));
            matched = !memcmp(uuid.uuid,expected_uuid,sizeof(expected_uuid));
            seen = true;
        }
        cursor += command.cmdsize;
        bytes -= command.cmdsize;
    }
    return seen && matched && !bytes;
}
