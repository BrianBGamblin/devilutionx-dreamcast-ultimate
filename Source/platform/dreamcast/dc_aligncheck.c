/**
 * @file dc_aligncheck.c
 * @brief Finds misaligned memory accesses, which the SH4 faults on and emulators do not
 *
 * The DC_ALIGNCHECK build compiles and links everything with -fsanitize=alignment in recover
 * mode: before each 16- or 32-bit access through a pointer the compiler tests the address and
 * calls __ubsan_handle_type_mismatch_v1 if it is not a multiple of the type's alignment. This
 * file is that handler (there is no sanitizer library for the Dreamcast): it counts the calls per
 * source location and returns, so the game carries on and one run collects every such place it
 * reaches. Script command `m` prints them. On a real console each would be an address error,
 * i.e. a crash.
 */
#ifdef DC_ALIGNCHECK

#include <stdint.h>
#include <stdio.h>

#include <arch/irq.h>

/* Layout fixed by the compiler (GCC's ubsan type_mismatch_data, version 1). */
typedef struct {
	const char *file;
	uint32_t line;
	uint32_t column;
} UbsanLocation;

typedef struct {
	UbsanLocation location;
	const void *type;
	uint8_t logAlignment;
	uint8_t kind;
} UbsanTypeMismatch;

#define AC_SITES 512

static const UbsanTypeMismatch *Site[AC_SITES];
static uint32_t SiteCount[AC_SITES];
static uintptr_t SiteAddress[AC_SITES];
static uint32_t Sites, Overflow;

/* The calls to this only appear when the link generates code: keep it whatever looks unused. */
__attribute__((used, externally_visible, noinline))
void __ubsan_handle_type_mismatch_v1(const UbsanTypeMismatch *data, uintptr_t pointer)
{
	const int irq = irq_disable();
	uint32_t i;
	for (i = 0; i < Sites; i++) {
		if (Site[i] == data)
			break;
	}
	if (i == Sites) {
		if (Sites == AC_SITES) {
			Overflow++;
			irq_restore(irq);
			return;
		}
		Site[Sites] = data;
		SiteCount[Sites] = 0;
		SiteAddress[Sites] = pointer;
		Sites++;
	}
	SiteCount[i]++;
	irq_restore(irq);
}

void dc_aligncheck_dump(void)
{
	printf("ALIGN sites=%u more=%u\n", (unsigned)Sites, (unsigned)Overflow);
	for (uint32_t i = 0; i < Sites; i++) {
		const char *file = Site[i]->location.file != NULL ? Site[i]->location.file : "?";
		printf("ALIGN %u %s:%u:%u align=%u first=%08lx\n", (unsigned)SiteCount[i], file, (unsigned)Site[i]->location.line,
		    (unsigned)Site[i]->location.column, 1U << Site[i]->logAlignment, (unsigned long)SiteAddress[i]);
	}
}

#else

void dc_aligncheck_dump(void)
{
}

#endif
