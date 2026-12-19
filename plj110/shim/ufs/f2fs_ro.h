#pragma once
#include <stddef.h>
#include <stdint.h>
/* Read-only, serialized, bounded F2FS v1 subset. Reader addresses are 4KiB
 * partition-relative blocks. No keys, decryption, mounting or disk mutation.
 * Only a clean checkpoint is authoritative; no roll-forward recovery. */
enum plj110f_error {
 PLJ110F_NOT_F2FS=-40, PLJ110F_CORRUPT=-41, PLJ110F_UNSUPPORTED=-42,
 PLJ110F_UNCLEAN=-43, PLJ110F_IDENTITY=-44, PLJ110F_NOT_PINNED=-45,
 PLJ110F_EXTENT=-46, PLJ110F_READ=-47
};
struct plj110f_reader { void *context; int (*read)(void *,uint64_t,void *); uint64_t blocks; };
struct plj110f_info {
 uint64_t blocks,checkpoint_version,size;
 uint32_t cp,nat,main,ssa,nat_segments,cp_payload,features;
 uint32_t selected_cp,checkpoint_flags,inode,node_block,checked_blocks;
 uint8_t uuid[16],inline_flags;
 unsigned super_copy,pinned;
};
int plj110f_super(const struct plj110f_reader *,struct plj110f_info *);
/* Verify known inode and every block of a small contiguous pinned file.
 * Supports inode addresses plus two direct nodes (not indirect/compression).
 * Does not resolve pathname or prove lifetime against inode reuse. */
int plj110f_check_pin(const struct plj110f_reader *,struct plj110f_info *,uint32_t inode,
                  uint64_t expected_bytes,uint32_t expected_first);
