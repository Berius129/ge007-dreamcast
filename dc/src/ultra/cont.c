/*
 * ge007-dreamcast: controllers (SI), the save EEPROM and the Controller Pak.
 *
 * Dreamcast pads through KOS's maple driver, as N64 pads. Provisional mapping:
 *   stick -> stick (scaled to the N64's +-80)      A -> A        B -> B
 *   right trigger -> Z (fire)   left trigger -> R (aim)   X -> L   Start -> Start
 *   D-pad -> C buttons (look / strafe)            Y -> D-pad up
 * The EEPROM (4 Kbit, the game's saves) is kept in RAM for now: the VMU comes later.
 * No Controller Pak.
 */
#include "dc_ultra.h"

#define MAXPADS 4

/* The Dreamcast pad's buttons (cont_state_t.buttons), by value: KOS names them CONT_A, CONT_B,
   CONT_START..., and the N64's os.h, included after it, redefines CONT_A (0x8000), CONT_B and
   CONT_START with its own values. Tested with those, A, B and Start never registered. */
#define MAPLE_B          (1u << 1)
#define MAPLE_A          (1u << 2)
#define MAPLE_START      (1u << 3)
#define MAPLE_DPAD_UP    (1u << 4)
#define MAPLE_DPAD_DOWN  (1u << 5)
#define MAPLE_DPAD_LEFT  (1u << 6)
#define MAPLE_DPAD_RIGHT (1u << 7)
#define MAPLE_Y          (1u << 9)
#define MAPLE_X          (1u << 10)

static OSContPad sPads[MAXPADS];

static s8 stick(int v) {
    v = v * 80 / 128;
    if (v > -6 && v < 6) {
        v = 0; /* the Dreamcast stick rests a little off centre */
    }
    return (s8) (v < -80 ? -80 : v > 80 ? 80 : v);
}

/* Debug: DC_AUTOPAD=n (DC_CFLAGS=-DDC_AUTOPAD=7 dc/build.sh) drives the front end from pad 1
   until menu n (front.c's MENU_*), by the menu showing: Start on the intro and the title, A on the folder,
   mode, mission (Dam, where the cursor starts) and difficulty (Agent) screens, Start on the
   briefing. 7 stops at mission select, 11 runs the mission. Every menu change is logged. For
   testing the menus in Flycast unattended. */
#ifdef DC_AUTOPAD
extern s32 current_menu;

static u16 autopad(void) {
    static s32 last = -2, polls;
    u16 press;

    if (current_menu != last) {
        dc_log("menu: %d\n", (int) current_menu);
        last = current_menu;
        polls = 0;
    }
    polls++;
    if (current_menu >= DC_AUTOPAD) {
        return 0;
    }
    switch (current_menu) {
    case 0:  /* the legal screen, the logos and the gun barrel: skipped */
    case 1:
    case 2:
    case 3:
    case 4:  /* the title */
    case 10: /* the briefing */
        press = START_BUTTON;
        break;
    case 5: /* the folders */
    case 6: /* the mode */
    case 7: /* the missions */
    case 8: /* the difficulty */
        press = A_BUTTON;
        break;
    default:
        return 0;
    }
    /* held 6 polls after 90 on the menu, again every 120 if the menu stays */
    return polls >= 90 && (polls - 90) % 120 < 6 ? press : 0;
}
#endif

static void read_pads(void) {
    int n;

    for (n = 0; n < MAXPADS; n++) {
        maple_device_t *dev = maple_enum_type(n, MAPLE_FUNC_CONTROLLER);
        cont_state_t *st = dev != NULL ? (cont_state_t *) maple_dev_status(dev) : NULL;
        OSContPad *p = &sPads[n];
        u16 b = 0;

        if (st == NULL) {
            memset(p, 0, sizeof(*p));
            p->errno = CONT_NO_RESPONSE_ERROR;
            continue;
        }
        if (st->buttons & MAPLE_A) b |= A_BUTTON;
        if (st->buttons & MAPLE_B) b |= B_BUTTON;
        if (st->buttons & MAPLE_X) b |= L_TRIG;
        if (st->buttons & MAPLE_Y) b |= U_JPAD;
        if (st->buttons & MAPLE_START) b |= START_BUTTON;
        if (st->buttons & MAPLE_DPAD_UP) b |= U_CBUTTONS;
        if (st->buttons & MAPLE_DPAD_DOWN) b |= D_CBUTTONS;
        if (st->buttons & MAPLE_DPAD_LEFT) b |= L_CBUTTONS;
        if (st->buttons & MAPLE_DPAD_RIGHT) b |= R_CBUTTONS;
        if (st->rtrig > 128) b |= Z_TRIG;
        if (st->ltrig > 128) b |= R_TRIG;
#ifdef DC_AUTOPAD
        if (n == 0) {
            b |= autopad();
        }
#endif
#ifdef DC_PADLOG
        /* Debug: DC_PADLOG=1 logs every change of pad 1 (maple buttons, triggers, N64 buttons) */
        if (n == 0) {
            static u32 lastraw = ~0u;
            const u32 raw = st->buttons ^ ((u32) (st->ltrig > 128) << 30) ^ ((u32) (st->rtrig > 128) << 31);

            if (raw != lastraw) {
                dc_log("pad: maple %08x lt %d rt %d -> n64 %04x\n", (unsigned int) st->buttons, st->ltrig,
                       st->rtrig, (unsigned int) b);
                lastraw = raw;
            }
        }
#endif
        p->button = b;
        p->stick_x = stick(st->joyx);
        p->stick_y = stick(-st->joyy); /* the N64's y is up */
        p->errno = 0;
    }
}

static void fill_status(u8 *bitpattern, OSContStatus *data) {
    u8 bits = 0;
    int n;

    for (n = 0; n < MAXPADS; n++) {
        const int present = maple_enum_type(n, MAPLE_FUNC_CONTROLLER) != NULL;

        if (data != NULL) {
            data[n].type = present ? CONT_TYPE_NORMAL : 0;
            data[n].status = 0;
            data[n].errno = present ? 0 : CONT_NO_RESPONSE_ERROR;
        }
        if (present) {
            bits |= 1 << n;
        }
    }
    if (bitpattern != NULL) {
        *bitpattern = bits;
    }
}

static OSContStatus sStatus[MAXPADS];

s32 osContInit(OSMesgQueue *mq, u8 *bitpattern, OSContStatus *data) {
    (void) mq;
    fill_status(bitpattern, data);
    return 0;
}

/* The SI "transfer" is done at once: the completion message goes to mq */
s32 osContStartQuery(OSMesgQueue *mq) {
    fill_status(NULL, sStatus);
    osSendMesg(mq, NULL, OS_MESG_NOBLOCK);
    return 0;
}

void osContGetQuery(OSContStatus *data) {
    memcpy(data, sStatus, sizeof(sStatus));
}

s32 osContStartReadData(OSMesgQueue *mq) {
    read_pads();
    osSendMesg(mq, NULL, OS_MESG_NOBLOCK);
    return 0;
}

void osContGetReadData(OSContPad *data) {
    memcpy(data, sPads, sizeof(sPads));
}

/* ---- EEPROM: 4 Kbit = 64 blocks of 8 bytes ---- */

static u8 sEeprom[EEPROM_MAXBLOCKS * EEPROM_BLOCK_SIZE];

s32 osEepromProbe(OSMesgQueue *mq) {
    (void) mq;
    return EEPROM_TYPE_4K;
}

s32 osEepromLongRead(OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    (void) mq;
    if (address * EEPROM_BLOCK_SIZE + nbytes > (int) sizeof(sEeprom)) {
        return -1;
    }
    memcpy(buffer, &sEeprom[address * EEPROM_BLOCK_SIZE], nbytes);
    return 0;
}

s32 osEepromLongWrite(OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    (void) mq;
    if (address * EEPROM_BLOCK_SIZE + nbytes > (int) sizeof(sEeprom)) {
        return -1;
    }
    memcpy(&sEeprom[address * EEPROM_BLOCK_SIZE], buffer, nbytes);
    return 0;
}

s32 osEepromRead(OSMesgQueue *mq, u8 address, u8 *buffer) {
    return osEepromLongRead(mq, address, buffer, EEPROM_BLOCK_SIZE);
}

s32 osEepromWrite(OSMesgQueue *mq, u8 address, u8 *buffer) {
    return osEepromLongWrite(mq, address, buffer, EEPROM_BLOCK_SIZE);
}

/* ---- Controller Pak: none ---- */

s32 osPfsInit(OSMesgQueue *mq, OSPfs *pfs, int channel) {
    (void) mq;
    (void) pfs;
    (void) channel;
    return PFS_ERR_NOPACK;
}

/* libultra internals the game's own Controller Pak code calls */
u8 __osContLastCmd;
/* The PIF's RAM (OSPifRam: 15 command words and a status word) */
u32 __osPfsPifRam[16] __attribute__((aligned(16)));

void __osSiGetAccess(void) {
}

void __osSiRelAccess(void) {
}

s32 __osSiRawStartDma(s32 direction, void *dramAddr) {
    (void) direction;
    (void) dramAddr;
    return 0;
}

u8 __osContAddressCrc(u16 addr) {
    (void) addr;
    return 0;
}

s32 __osContRamRead(OSMesgQueue *mq, int channel, u16 address, u8 *buffer) {
    (void) mq;
    (void) channel;
    (void) address;
    (void) buffer;
    return PFS_ERR_NOPACK;
}

s32 __osContRamWrite(OSMesgQueue *mq, int channel, u16 address, u8 *buffer, int force) {
    (void) mq;
    (void) channel;
    (void) address;
    (void) buffer;
    (void) force;
    return PFS_ERR_NOPACK;
}
