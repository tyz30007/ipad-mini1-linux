#ifndef P105_TUSB_CONFIG_H
#define P105_TUSB_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CFG_TUSB_MCU
#define CFG_TUSB_MCU              OPT_MCU_RP2040
#endif
#ifndef CFG_TUSB_OS
#define CFG_TUSB_OS               OPT_OS_PICO
#endif
#define CFG_TUSB_RHPORT0_MODE     OPT_MODE_HOST
#define CFG_TUSB_MEM_SECTION
#define CFG_TUSB_MEM_ALIGN        __attribute__((aligned(4)))

#define CFG_TUH_ENABLED           1
#define CFG_TUH_MAX_SPEED         OPT_MODE_FULL_SPEED
#define CFG_TUH_API_EDPT_XFER     1
#define CFG_TUH_ENDPOINT_MAX      8

/* Apple DFU DNLOAD uses 0x800 (2048) byte control transfers. */
#define CFG_TUH_ENUMERATION_BUFSIZE 2112

/* Direct raw EP0 + bulk EP4 transfers; no standard class drivers needed. */
#define CFG_TUH_HUB               0
#define CFG_TUH_CDC               0
#define CFG_TUH_HID               0
#define CFG_TUH_MSC               0
#define CFG_TUH_VENDOR            0
#define CFG_TUH_DEVICE_MAX        2

#ifdef __cplusplus
}
#endif

#endif
