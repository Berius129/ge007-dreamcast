/*
 * ge007-dreamcast: libultra on KallistiOS, shared between the shim's files.
 */
#ifndef DC_ULTRA_H
#define DC_ULTRA_H

#include <kos.h>
/* libultra declares bcopy/bcmp/bzero with int sizes, newlib with size_t: in the shim,
   libultra's declarations are renamed (the game links to newlib's, the same calls) */
#define bcopy dc_ultra_bcopy
#define bcmp dc_ultra_bcmp
#define bzero dc_ultra_bzero
#include <ultra64.h>
#undef bcopy
#undef bcmp
#undef bzero

/* The cartridge ROM: the user's .z64 on the disc (big-endian, as dumped) */
int dc_rom_open(void);
void dc_rom_read(void *dst, u32 offset, u32 size);
void dc_rom_preload(u32 start, u32 end);
void dc_rom_swap16(u32 offset, u32 size);
void dc_audio_run_task(OSTask *task);
u32 dc_rom_size(void);

/* An OS_EVENT_* happened: its registered message goes to its queue (osSetEventMesg) */
void dc_post_event(OSEvent e);
void dc_retry_events(void); /* events a full queue refused, sent again */

/* Debug output (dcload console / serial) */
void dc_log(const char *fmt, ...);

#endif
