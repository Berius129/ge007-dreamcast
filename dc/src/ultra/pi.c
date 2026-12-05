/*
 * ge007-dreamcast: the cartridge (PI) on the Dreamcast: the user's ROM image on the disc.
 * The game asks for ROM offsets (romCopy with the obseg symbols, which
 * dc/tools/gen_romsyms.py sets to US ROM offsets); a PI address with the cartridge base
 * (0x10000000) is taken the same way.
 *
 * Where the ROM is read from:
 *  1. GE007.Z64 in the GD-ROM's high-density area (track 3, LBA 45000, as dc/make_disc.sh
 *     builds it). KOS's /cd only mounts the low-density area's file system, so this reads
 *     the high-density TOC, finds the file in that track's ISO 9660 root directory and
 *     reads its sectors directly, through a small cache.
 *  2. Otherwise through KOS's file system: /cd (a CD-R) or /pc (dcload while developing).
 */
#include "dc_ultra.h"

static mutex_t sRomLock = MUTEX_INITIALIZER;
static u32 sRomSize;

/* 1: sectors of the GD-ROM */
static int sRomOnGd;
static uint32_t sRomLba; /* the file's first sector, as cdrom_read_sectors counts them */

#define CHUNK_SECTORS 16 /* 32 KB */
#define CHUNKS 16        /* 512 KB of cache */
static struct {
    u32 index; /* which chunk of the file (offset / 32 KB), ~0 if empty */
    u32 used;  /* for LRU */
} sChunks[CHUNKS];
static u8 sChunkData[CHUNKS][CHUNK_SECTORS * 2048] __attribute__((aligned(32)));
static u32 sChunkClock;

/* A range of the ROM kept in RAM: the sound banks' samples, which the audio library DMAs a
   few hundred bytes at a time, all over them, every audio frame */
static u8 *sResident;
static u32 sResidentStart, sResidentEnd;

/* 2: a file */
static file_t sRomFile = -1;

static const char *const sRomPaths[] = {
    "/cd/GE007.Z64", "/pc/ge007.z64", "/pc/baserom.u.z64",
};

static u32 le32(const u8 *p) {
    return (u32) p[0] | ((u32) p[1] << 8) | ((u32) p[2] << 16) | ((u32) p[3] << 24);
}

/* The ISO 9660 name (without ";1") is name, ignoring case */
static int iso_name_is(const u8 *rec, const char *name) {
    const int len = rec[32];
    int i;

    for (i = 0; i < len && rec[33 + i] != ';'; i++) {
        int a = rec[33 + i], b = (unsigned char) name[i];

        if (b == 0 || (a | 0x20) != (b | 0x20)) {
            return 0;
        }
    }
    return name[i] == 0;
}

static int open_gd(const char *name) {
    static u8 sector[2048] __attribute__((aligned(32)));
    CDROM_TOC toc;
    uint32_t base, root, root_size, s;

    if (cdrom_read_toc(&toc, true) != 0 || (base = cdrom_locate_data_track(&toc)) == 0) {
        return 0;
    }
    /* The primary volume descriptor: the track's sector 16 */
    if (cdrom_read_sectors(sector, base + 16, 1) != 0 || memcmp(sector, "\001CD001", 6) != 0) {
        return 0;
    }
    /* Extents count from the disc's start; cdrom_read_sectors adds the 150-sector lead-in */
    root = le32(&sector[156 + 2]) + 150;
    root_size = le32(&sector[156 + 10]);
    for (s = 0; s < (root_size + 2047) / 2048; s++) {
        u32 i = 0;

        if (cdrom_read_sectors(sector, root + s, 1) != 0) {
            return 0;
        }
        while (i < 2048 && sector[i] != 0) {
            if (iso_name_is(&sector[i], name)) {
                sRomLba = le32(&sector[i + 2]) + 150;
                sRomSize = le32(&sector[i + 10]);
                sRomOnGd = 1;
                for (i = 0; i < CHUNKS; i++) {
                    sChunks[i].index = ~0u;
                }
                return 1;
            }
            i += sector[i];
        }
    }
    return 0;
}

int dc_rom_open(void) {
    unsigned int i;

    if (sRomOnGd || sRomFile >= 0) {
        return 1;
    }
    if (open_gd("GE007.Z64")) {
        dc_log("ROM: GE007.Z64 on the GD-ROM, %u bytes\n", (unsigned int) sRomSize);
        return 1;
    }
    for (i = 0; i < sizeof(sRomPaths) / sizeof(sRomPaths[0]); i++) {
        sRomFile = fs_open(sRomPaths[i], O_RDONLY);
        if (sRomFile >= 0) {
            sRomSize = (u32) fs_total(sRomFile);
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

/* The cached 32 KB chunk holding chunk index c of the file */
static const u8 *chunk(u32 c) {
    u32 i, victim = 0;

    for (i = 0; i < CHUNKS; i++) {
        if (sChunks[i].index == c) {
            sChunks[i].used = ++sChunkClock;
            return sChunkData[i];
        }
        if (sChunks[i].used < sChunks[victim].used) {
            victim = i;
        }
    }
    {
        const u32 first = c * CHUNK_SECTORS;
        const u32 total = (sRomSize + 2047) / 2048;
        const u32 n = first + CHUNK_SECTORS <= total ? CHUNK_SECTORS : total - first;

        if (cdrom_read_sectors(sChunkData[victim], sRomLba + first, n) != 0) {
            dc_log("ROM: read error at sector %u\n", (unsigned int) first);
            memset(sChunkData[victim], 0, sizeof(sChunkData[victim]));
        }
    }
    sChunks[victim].index = c;
    sChunks[victim].used = ++sChunkClock;
    return sChunkData[victim];
}

void dc_rom_read(void *dst, u32 offset, u32 size) {
    u8 *out = dst;

    offset &= 0x0FFFFFFF;
    if (sResident != NULL && offset >= sResidentStart && offset + size <= sResidentEnd) {
        memcpy(dst, sResident + (offset - sResidentStart), size);
        return;
    }
    if ((!sRomOnGd && sRomFile < 0) || offset >= sRomSize) {
        memset(dst, 0, size);
        return;
    }
    if (offset + size > sRomSize) {
        memset(out + (sRomSize - offset), 0, offset + size - sRomSize);
        size = sRomSize - offset;
    }
    mutex_lock(&sRomLock);
    if (sRomOnGd) {
        const u32 chunk_bytes = CHUNK_SECTORS * 2048;

        while (size > 0) {
            const u32 at = offset % chunk_bytes;
            const u32 n = size < chunk_bytes - at ? size : chunk_bytes - at;

            memcpy(out, chunk(offset / chunk_bytes) + at, n);
            out += n;
            offset += n;
            size -= n;
        }
    } else {
        fs_seek(sRomFile, offset, SEEK_SET);
        fs_read(sRomFile, out, size);
    }
    mutex_unlock(&sRomLock);
}

void dc_rom_preload(u32 start, u32 end) {
    u8 *mem = memalign(32, end - start);

    if (mem == NULL) {
        dc_log("ROM: no room for %u bytes at %08x\n", (unsigned int) (end - start), (unsigned int) start);
        return;
    }
    dc_rom_read(mem, start, end - start);
    sResident = mem, sResidentStart = start, sResidentEnd = end;
    dc_log("ROM: %08x-%08x in RAM\n", (unsigned int) start, (unsigned int) end);
}

/* 16-bit samples, big-endian in the ROM, made native in the resident range */
void dc_rom_swap16(u32 offset, u32 size) {
    u32 k;

    offset &= 0x0FFFFFFF;
    if (sResident == NULL || offset < sResidentStart || offset + size > sResidentEnd) {
        dc_log("ROM: 16-bit samples at %08x not resident\n", (unsigned int) offset);
        return;
    }
    for (k = 0; k + 1 < size; k += 2) {
        u8 *p = sResident + (offset - sResidentStart) + k, t = p[0];

        p[0] = p[1], p[1] = t;
    }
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
