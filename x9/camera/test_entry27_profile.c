// SPDX-License-Identifier: MIT
// Test synthetic load-command records only. No system image is read or loaded.
#include <assert.h>
#include <stdio.h>
#include "entry27_profile.h"

struct commands {
    struct uuid_command uuid;
    struct load_command other;
};

static struct commands known(void)
{
    return (struct commands){
        .uuid = {LC_UUID,sizeof(struct uuid_command),
            {0x99,0x5f,0xc2,0x2b,0x41,0xbd,0x37,0xb4,0x81,0x2f,0x26,0x86,0xb8,0x1c,0x26,0x94}},
        .other = {LC_SOURCE_VERSION,sizeof(struct load_command)}
    };
}

int main(void)
{
    struct commands c = known();
    struct mach_header_64 h = {.magic=MH_MAGIC_64,.ncmds=2,.sizeofcmds=sizeof(c)};
    assert(plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    c.uuid.uuid[0]++;
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    c = known();
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)-1));
    assert(!plj110_camera27_layout_matches(&h,NULL,sizeof(c)));
    c.uuid.cmd = LC_SOURCE_VERSION;
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    c = known();
    c.other.cmdsize = 0;
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    c.other.cmdsize = UINT32_MAX;
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    c = known();
    h.ncmds = 1;
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    h.ncmds = 3;
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    h.ncmds = 2;
    c.other.cmd = LC_UUID;
    assert(!plj110_camera27_layout_matches(&h,&c,sizeof(c)));
    struct uuid_command duplicate[] = {c.uuid,c.uuid};
    h.sizeofcmds = sizeof(duplicate);
    assert(!plj110_camera27_layout_matches(&h,&duplicate,sizeof(duplicate)));
    puts("24A446 layout: exact receipt accepted, missing/duplicate/wrong UUID and malformed commands rejected");
}
