/**
 * @file dc_memtrack.c
 * @brief Heap allocation tracker for the DC_MEMTRACK diagnostic build
 *
 * The link wraps malloc/calloc/realloc/memalign/free (-Wl,--wrap). Every live block is recorded
 * with its size and where it was allocated from: the return address plus the first few code
 * addresses on the stack (the callers). Blocks are summed per call site; the input-script command
 * `m 1` prints the table and tools/memtrack.py names the addresses from the linker map.
 *
 * The tables (about 450 KB) live in the top 512 KB of video memory (see dc_vram_heap.hpp), so
 * the tracker does not change how much main RAM the game has. Built only with DC_MEMTRACK=1.
 */
#include <stdint.h>

#ifdef DC_MEMTRACK

#include <malloc.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <arch/irq.h>
#include <kos/thread.h>

void *__real_malloc(size_t size);
void *__real_calloc(size_t n, size_t size);
void *__real_realloc(void *p, size_t size);
void *__real_memalign(size_t align, size_t size);
void __real_free(void *p);

extern char _etext;

#define MT_SLOTS 32768 /* live blocks, power of two */
#define MT_SITES 4096  /* distinct call sites, power of two */
#define MT_DEPTH 6     /* return address + 5 callers */
#define MT_SCAN_BYTES 1024
#define MT_TOMBSTONE 1u

typedef struct {
	uint32_t addr[MT_DEPTH];
	uint32_t bytes;
	uint32_t count;
} MtSite;

#define MT_VRAM 0xa5780000u
static uint32_t *const SlotPtr = (uint32_t *)MT_VRAM;
static uint32_t *const SlotSize = (uint32_t *)(MT_VRAM + MT_SLOTS * 4);
static uint16_t *const SlotSite = (uint16_t *)(MT_VRAM + MT_SLOTS * 8);
static MtSite *const Sites = (MtSite *)(MT_VRAM + MT_SLOTS * 10);
static int Ready;
static uint32_t LiveBlocks, LiveBytes, PeakBytes, LostBlocks, LostSites;

static uint32_t HashPtr(uint32_t p)
{
	return ((p >> 3) * 2654435761u) >> 17;
}

/* Call with interrupts off. */
static void Init(void)
{
	if (Ready)
		return;
	memset((void *)MT_VRAM, 0, MT_SLOTS * 10 + MT_SITES * sizeof(MtSite));
	Ready = 1;
}

static void Capture(uint32_t ra, uint32_t *out)
{
	uint32_t local;
	uintptr_t sp = (uintptr_t)&local & ~3u;
	uintptr_t top = sp;
	const kthread_t *thd = thd_get_current();
	int depth = 1;
	memset(out, 0, MT_DEPTH * sizeof(uint32_t));
	out[0] = ra;
	if (thd != NULL)
		top = thd->stack != NULL ? (uintptr_t)thd->stack + thd->stack_size : 0x8d000000u;
	if (top > sp + MT_SCAN_BYTES)
		top = sp + MT_SCAN_BYTES;
	for (uintptr_t p = sp; p < top && depth < MT_DEPTH; p += 4) {
		const uint32_t v = *(const uint32_t *)p;
		if (v >= 0x8c010000u && v < (uint32_t)(uintptr_t)&_etext && (v & 1) == 0 && v != out[depth - 1])
			out[depth++] = v;
	}
}

/* Call with interrupts off. Site 0 collects what does not fit the table. */
static uint32_t FindSite(const uint32_t *addr)
{
	uint32_t h = 0;
	for (int i = 0; i < MT_DEPTH; i++)
		h = (h ^ addr[i]) * 16777619u;
	h = (h >> 8) & (MT_SITES - 1);
	for (uint32_t n = 0; n < MT_SITES; n++) {
		const uint32_t i = (h + n) & (MT_SITES - 1);
		if (i == 0)
			continue;
		if (Sites[i].addr[0] == 0) {
			memcpy(Sites[i].addr, addr, sizeof(Sites[i].addr));
			return i;
		}
		if (memcmp(Sites[i].addr, addr, sizeof(Sites[i].addr)) == 0)
			return i;
	}
	LostSites++;
	return 0;
}

static void Add(void *p, uint32_t ra)
{
	uint32_t addr[MT_DEPTH];
	if (p == NULL)
		return;
	Capture(ra, addr);
	const uint32_t size = (uint32_t)malloc_usable_size(p);
	const int irq = irq_disable();
	Init();
	uint32_t i = HashPtr((uint32_t)(uintptr_t)p);
	uint32_t n = 0;
	while (n < MT_SLOTS && SlotPtr[i] > MT_TOMBSTONE) {
		i = (i + 1) & (MT_SLOTS - 1);
		n++;
	}
	if (n == MT_SLOTS) {
		LostBlocks++;
	} else {
		const uint32_t site = FindSite(addr);
		SlotPtr[i] = (uint32_t)(uintptr_t)p;
		SlotSize[i] = size;
		SlotSite[i] = (uint16_t)site;
		Sites[site].bytes += size;
		Sites[site].count++;
		LiveBlocks++;
		LiveBytes += size;
		if (LiveBytes > PeakBytes)
			PeakBytes = LiveBytes;
	}
	irq_restore(irq);
}

static void Remove(void *p)
{
	if (p == NULL)
		return;
	const int irq = irq_disable();
	Init();
	uint32_t i = HashPtr((uint32_t)(uintptr_t)p);
	for (uint32_t n = 0; n < MT_SLOTS && SlotPtr[i] != 0; n++) {
		if (SlotPtr[i] == (uint32_t)(uintptr_t)p) {
			MtSite *site = &Sites[SlotSite[i]];
			site->bytes -= SlotSize[i];
			site->count--;
			LiveBlocks--;
			LiveBytes -= SlotSize[i];
			SlotPtr[i] = MT_TOMBSTONE;
			break;
		}
		i = (i + 1) & (MT_SLOTS - 1);
	}
	irq_restore(irq);
}

/* A refused request: how much, and who asked (tools/memtrack.py or addr2line names the address). */
static void Refused(size_t size, uint32_t from)
{
	if (size != 0)
		printf("MEMTRACK refused %u bytes, asked from %08lx\n", (unsigned)size, (unsigned long)from);
}

void *__wrap_malloc(size_t size)
{
	void *p = __real_malloc(size);
	Add(p, (uint32_t)(uintptr_t)__builtin_return_address(0));
	if (p == NULL)
		Refused(size, (uint32_t)(uintptr_t)__builtin_return_address(0));
	return p;
}

void *__wrap_calloc(size_t n, size_t size)
{
	void *p = __real_calloc(n, size);
	Add(p, (uint32_t)(uintptr_t)__builtin_return_address(0));
	if (p == NULL)
		Refused(n * size, (uint32_t)(uintptr_t)__builtin_return_address(0));
	return p;
}

void *__wrap_memalign(size_t align, size_t size)
{
	void *p = __real_memalign(align, size);
	Add(p, (uint32_t)(uintptr_t)__builtin_return_address(0));
	if (p == NULL)
		Refused(size, (uint32_t)(uintptr_t)__builtin_return_address(0));
	return p;
}

void *__wrap_realloc(void *old, size_t size)
{
	Remove(old);
	void *p = __real_realloc(old, size);
	/* a failed realloc leaves the old block alive */
	Add(p != NULL || size == 0 ? p : old, (uint32_t)(uintptr_t)__builtin_return_address(0));
	return p;
}

void __wrap_free(void *p)
{
	Remove(p);
	/* What is freed is overwritten, so that anything still using it shows: a console faults on
	   the stale pointers in it, an emulator does not. */
	if (p != NULL)
		memset(p, 0xDD, malloc_usable_size(p));
	__real_free(p);
}

void dc_memtrack_dump(void)
{
	const struct mallinfo mi = mallinfo();
	printf("MT begin blocks=%u bytes=%u peak=%u heap_used=%d lost_blocks=%u lost_sites=%u\n",
	    (unsigned)LiveBlocks, (unsigned)LiveBytes, (unsigned)PeakBytes, mi.uordblks,
	    (unsigned)LostBlocks, (unsigned)LostSites);
	for (uint32_t i = 0; i < MT_SITES; i++) {
		const MtSite *s = &Sites[i];
		if (s->count == 0)
			continue;
		printf("MT %u %u", (unsigned)s->count, (unsigned)s->bytes);
		for (int d = 0; d < MT_DEPTH; d++)
			printf(" %08lx", (unsigned long)s->addr[d]);
		printf("\n");
	}
	printf("MT end\n");
}

/*
 * Where the live blocks are: one `ML` line per block of 16 KB or more (address, size, call
 * site) and one `MH` line per 256 KB of address space for the smaller ones. For finding what
 * splits the heap when a large file will not fit although enough is free in total.
 */
void dc_memtrack_layout_whole(void)
{
	static uint32_t smallCount[64];
	static uint32_t smallBytes[64];
	const struct mallinfo mi = mallinfo();
	memset(smallCount, 0, sizeof(smallCount));
	memset(smallBytes, 0, sizeof(smallBytes));
	printf("ML begin heap_used=%d heap_free=%d arena=%d\n", mi.uordblks, mi.fordblks, mi.arena);
	for (uint32_t i = 0; i < MT_SLOTS; i++) {
		const uint32_t p = SlotPtr[i];
		if (p == 0 || p == MT_TOMBSTONE)
			continue;
		if (SlotSize[i] >= 16 * 1024) {
			const MtSite *s = &Sites[SlotSite[i]];
			printf("ML %08lx %u %08lx %08lx %08lx %08lx\n", (unsigned long)p, (unsigned)SlotSize[i],
			    (unsigned long)s->addr[0], (unsigned long)s->addr[1], (unsigned long)s->addr[2], (unsigned long)s->addr[3]);
		} else {
			const uint32_t bucket = ((p - 0x8c000000u) >> 18) & 63;
			smallCount[bucket]++;
			smallBytes[bucket] += SlotSize[i];
		}
	}
	for (uint32_t b = 0; b < 64; b++) {
		if (smallCount[b] != 0)
			printf("MH %08lx %u %u\n", (unsigned long)(0x8c000000u + (b << 18)), (unsigned)smallCount[b], (unsigned)smallBytes[b]);
	}
	printf("ML end\n");
}

/*
 * Every live block in the upper part of the heap (the top `span` bytes below the heap's end),
 * with where it was allocated from. Called when a level has just been unloaded: what is
 * still up there then is what stands in the way of the next level's largest file.
 * tools/addr.py names the addresses.
 */
void dc_memtrack_layout(uint32_t span)
{
	extern void *sbrk(ptrdiff_t);
	const uint32_t top = (uint32_t)(uintptr_t)sbrk(0);
	const uint32_t from = top - span;
	unsigned shown = 0;
	printf("ML begin heap top %08lx, blocks above %08lx\n", (unsigned long)top, (unsigned long)from);
	for (uint32_t i = 0; i < MT_SLOTS && shown < 600; i++) {
		if (SlotPtr[i] <= MT_TOMBSTONE || SlotPtr[i] < from)
			continue;
		const MtSite *s = &Sites[SlotSite[i]];
		printf("ML %08lx %u", (unsigned long)SlotPtr[i], (unsigned)SlotSize[i]);
		for (int d = 0; d < MT_DEPTH; d++)
			printf(" %08lx", (unsigned long)s->addr[d]);
		printf("\n");
		shown++;
	}
	printf("ML end\n");
}

#else

void dc_memtrack_dump(void)
{
}

void dc_memtrack_layout_whole(void)
{
}

void dc_memtrack_layout(uint32_t span)
{
	(void)span;
}

#endif
