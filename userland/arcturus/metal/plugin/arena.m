/*
 * Small bytes for a stage, in arenas a command buffer takes from a pool and gives back.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

#define HM_ARENA_POOL 64
static pthread_mutex_t hm_arena_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray *hm_arena_pool;

/* an arena, retained: the pool's or a new one */
ArcturusBuffer *
hm_arena_take(id<MTLDevice> device)
{
	ArcturusBuffer *arena = nil;

	pthread_mutex_lock(&hm_arena_lock);
	if ([hm_arena_pool count] != 0) {
		arena = [[hm_arena_pool lastObject] retain];
		[hm_arena_pool removeLastObject];
	}
	pthread_mutex_unlock(&hm_arena_lock);
	return arena != nil ? arena : [device newBufferWithLength:HM_ARENA_BYTES options:0];
}

void
hm_arenas_give(NSArray *arenas)
{
	pthread_mutex_lock(&hm_arena_lock);
	if (hm_arena_pool == nil) hm_arena_pool = [[NSMutableArray alloc] init];
	for (ArcturusBuffer *arena in arenas) {
		if ([hm_arena_pool count] < HM_ARENA_POOL) [hm_arena_pool addObject:arena];
	}
	pthread_mutex_unlock(&hm_arena_lock);
}
