/*
 * ge007-dreamcast: the cartridge (PI) on the Dreamcast: the user's ROM image on the disc,
 * read with KOS's file system. The game asks for ROM offsets (romCopy with the obseg
 * symbols, which dc/tools/gen_romsyms.py sets to US ROM offsets); a PI address with the
 * cartridge base (0x10000000) is taken the same way.
 */
#include "dc_ultra.h"

static file_t sRom = -1;
static u32 sRomSize;
static mutex_t sRomLock = MUTEX_INITIALIZER;

/* Where the ROM may be: on the disc, or on the PC through dcload while developing */
static const char *const sRomPaths[] = {
    "/cd/GE007.Z64", "/cd/ge007.z64", "/pc/ge007.z64", "/pc/baserom.u.z64",
};

int dc_rom_open(void) {
    unsigned int i;

    if (sRom >= 0) {
        return 1;
    }
    for (i = 0; i < sizeof(sRomPaths) / sizeof(sRomPaths[0]); i++) {
        sRom = fs_open(sRomPaths[i], O_RDONLY);
        if (sRom >= 0) {
            sRomSize = (u32) fs_total(sRom);
            dc_log("ROM: %s, %u bytes\n", sRomPaths[i], (unsigned int) sRomSize);
            return 1;
        }
    }
    dc_log("ROM: not found (GE007.Z64 on the disc)\n");
    return 0;
}

u32 dc_rom_size(void) {
    return sRomSize;
}

void dc_rom_read(void *dst, u32 offset, u32 size) {
    offset &= 0x0FFFFFFF;
    if (sRom < 0 || offset >= sRomSize) {
        memset(dst, 0, size);
        return;
    }
    if (offset + size > sRomSize) {
        memset((u8 *) dst + (sRomSize - offset), 0, offset + size - sRomSize);
        size = sRomSize - offset;
    }
    mutex_lock(&sRomLock);
    fs_seek(sRom, offset, SEEK_SET);
    fs_read(sRom, dst, size);
    mutex_unlock(&sRomLock);
}

void osCreatePiManager(OSPri pri, OSMesgQueue *cmdQ, OSMesg *cmdBuf, s32 cmdMsgCnt) {
    (void) pri;
    osCreateMesgQueue(cmdQ, cmdBuf, cmdMsgCnt);
}

/* A DMA is done at once; its message goes back as the PI manager's would */
s32 osPiStartDma(OSIoMesg *mb, s32 priority, s32 direction, u32 devAddr, void *vAddr, u32 nbytes,
                 OSMesgQueue *mq) {
    (void) priority;
    if (direction == OS_READ) {
        dc_rom_read(vAddr, devAddr, nbytes);
    }
    mb->hdr.retQueue = mq;
    mb->dramAddr = vAddr;
    mb->devAddr = devAddr;
    mb->size = nbytes;
    osSendMesg(mq, (OSMesg) mb, OS_MESG_NOBLOCK);
    return 0;
}

s32 osPiRawStartDma(s32 direction, u32 devAddr, void *dramAddr, u32 size) {
    if (direction == OS_READ) {
        dc_rom_read(dramAddr, devAddr, size);
    }
    return 0;
}

/* A word as the N64 reads it: big-endian */
s32 osPiReadIo(u32 devAddr, u32 *data) {
    u8 b[4];

    dc_rom_read(b, devAddr, 4);
    *data = ((u32) b[0] << 24) | ((u32) b[1] << 16) | ((u32) b[2] << 8) | b[3];
    return 0;
}

s32 osPiWriteIo(u32 devAddr, u32 data) {
    (void) devAddr;
    (void) data;
    return 0;
}

u32 osPiGetStatus(void) {
    return 0; /* never busy */
}
