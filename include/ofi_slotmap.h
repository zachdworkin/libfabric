/*
 * Copyright (c) Intel Corporation. All rights reserved.
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * BSD license below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *      - Redistributions of source code must retain the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer.
 *
 *      - Redistributions in binary form must reproduce the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer in the documentation and/or other materials
 *        provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifndef _OFI_SLOTMAP_H_
#define _OFI_SLOTMAP_H_

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Slot map: a fixed set of slots reserved on behalf of an owner, with the
 * owner of every slot recorded. The map hands out slot indices; the caller
 * keeps whatever the slots stand for and translates an index to an address.
 *
 * OFI_DECLARE_SLOTMAP(name, nslots) defines struct name for exactly nslots
 * slots, 1 to OFI_SLOTMAP_MAX_SLOTS, and the functions listed below:
 *
 *   OFI_DECLARE_SLOTMAP(ofi_slotmap, 256);
 *
 *   struct name {
 *           uint32_t        avail;          number of free slots
 *           uint64_t        free_bits[];    bit i is set when slot i is free
 *           int16_t         owner[];        owner of slot i, or
 *                                           OFI_SLOT_NO_OWNER when free
 *   };
 *
 * owner is the record of who holds each slot. free_bits and avail are
 * derived from it so that reserve scans a few words instead of every owner.
 * Only the functions below change them. The map has no pointers, so it can
 * live in shared memory mapped at any address.
 *
 * name_init(map)                        mark every slot free
 * name_reserve(map, owner, want, slots) reserve up to "want" free slots for
 *                                       owner: lowest index first. Store
 *                                       them in slots and return how many were
 * 					 reserved
 * name_release(map, slot)               relinquish one reserved slot
 * name_release_owner(map, owner)        relinquish every slot reserved for
 * 					 owner and return how many were
 * 					 relinquished.
 * name_avail(map)                       return the number of open slots
 * name_owner(map, slot)                 return the owner of slot
 *
 * The map does no locking. Hold one lock around init, reserve and release.
 * avail and owner are plain loads that can be read unlocked as hints.
 * Owner ids are non-negative int16_t values.
 */

#define OFI_SLOT_NO_OWNER	(-1)
#define OFI_SLOTMAP_MAX_SLOTS	INT16_MAX

#define OFI_SLOTMAP_WORDS(nslots)	(((nslots) + 63) / 64)

static inline unsigned int ofi_slotmap_ctz64(uint64_t x)
{
#if defined(__GNUC__) || defined(__clang__)
	return (unsigned int) __builtin_ctzll(x);
#else
	unsigned int n = 0;

	while (!(x & 1)) {
		x >>= 1;
		n++;
	}
	return n;
#endif
}

#if defined(static_assert) || (defined(__cplusplus) && __cplusplus >= 201103L)
#define OFI_SLOTMAP_CHECK(name, cond)					\
	static_assert(cond, #name ": nslots is out of range")
#else
#define OFI_SLOTMAP_CHECK(name, cond)					\
	typedef char name ## _nslots_in_range[(cond) ? 1 : -1]
#endif

#define OFI_DECLARE_SLOTMAP(name, nslots)				\
OFI_SLOTMAP_CHECK(name, (nslots) >= 1 &&				\
		  (nslots) <= OFI_SLOTMAP_MAX_SLOTS);			\
									\
struct name {								\
	uint32_t	avail;						\
	uint64_t	free_bits[OFI_SLOTMAP_WORDS(nslots)];		\
	int16_t		owner[nslots];					\
};									\
									\
static inline void name ## _init(struct name *map)			\
{									\
	size_t i;							\
									\
	map->avail = (nslots);						\
	memset(map->free_bits, 0xff, sizeof(map->free_bits));		\
	if ((nslots) & 63)						\
		map->free_bits[OFI_SLOTMAP_WORDS(nslots) - 1] =		\
			(UINT64_C(1) << ((nslots) & 63)) - 1;		\
	for (i = 0; i < (nslots); i++)					\
		map->owner[i] = OFI_SLOT_NO_OWNER;			\
}									\
									\
static inline uint32_t name ## _avail(const struct name *map)		\
{									\
	return map->avail;						\
}									\
									\
static inline int16_t name ## _owner(const struct name *map,		\
				     size_t slot)			\
{									\
	assert(slot < (nslots));					\
	return map->owner[slot];					\
}									\
									\
static inline int name ## _reserve(struct name *map, int16_t owner,	\
				   int want, int16_t *slots)		\
{									\
	size_t w;							\
	unsigned int bit;						\
	int taken = 0;							\
									\
	assert(owner >= 0);						\
	for (w = 0; w < OFI_SLOTMAP_WORDS(nslots) &&			\
	     taken < want && map->avail; w++) {				\
		while (map->free_bits[w] && taken < want) {		\
			bit = ofi_slotmap_ctz64(map->free_bits[w]);	\
			map->free_bits[w] &= map->free_bits[w] - 1;	\
			slots[taken] = w * 64 + bit;			\
			map->owner[slots[taken]] = owner;		\
			map->avail--;					\
			taken++;					\
		}							\
	}								\
	return taken;							\
}									\
									\
static inline void name ## _release(struct name *map, size_t slot)	\
{									\
	assert(slot < (nslots));					\
	assert(map->owner[slot] != OFI_SLOT_NO_OWNER);			\
	map->owner[slot] = OFI_SLOT_NO_OWNER;				\
	map->free_bits[slot / 64] |= UINT64_C(1) << (slot % 64);	\
	map->avail++;							\
}									\
									\
static inline int name ## _release_owner(struct name *map,		\
					 int16_t owner)			\
{									\
	size_t slot;							\
	int released = 0;						\
									\
	assert(owner >= 0);						\
	for (slot = 0; slot < (nslots); slot++) {			\
		if (map->owner[slot] != owner)				\
			continue;					\
									\
		name ## _release(map, slot);				\
		released++;						\
	}								\
	return released;						\
}									\
void dummy ## name (void) /* work-around global ; scope */

#ifdef __cplusplus
}
#endif

#endif /* _OFI_SLOTMAP_H_ */
