#include "usb_gamepad.h"
#include "compiler/compiler_ld.h"
#include "ds5_usb_audio.h"
#include "audio.h"
#include "bt_hid_host.h"
#include "ds5_protocol.h"
#include "dse.h"
#include "config.h"
#include "state_mgr.h"
#include "remap.h"
#include "usbd_core.h"
#include "usb_dc.h"
#include "usbd_hid.h"
#include "bl616_glb.h"
#include "bflb_efuse.h"
#include "bflb_mtimer.h"
#include "board.h"
#include <string.h>
#include "board_config.h"
#include "debug_log.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "switch_pro.h"
#include "switch_usb.h"
#include "xbox.h"
#include "pro2.h"
#include "switch_test.h"
#include "firmware_update.h"
#include "host_trace.h"

static struct host_trace host_trace;
static uint8_t saved_host_trace[HOST_TRACE_SIZE];

/* Latched at enumeration: changing saved settings requires a reboot. */
static bool current_switch_mode;
static bool current_switch_mic;
static bool current_xbox_mode;
static bool current_pro2_mode;
static struct pro2_state pro2;
static struct usbd_interface pro2_bulk_intf;
static struct usbd_endpoint pro2_bulk_out_ep, pro2_bulk_in_ep;
static USB_NOCACHE_RAM_SECTION uint8_t pro2_bulk_out[512], pro2_bulk_reply[PRO2_REPLY_MAX], pro2_control_reply[64];
static volatile unsigned pro2_reply_len, pro2_reply_offset;
static volatile bool pro2_bulk_busy;
static struct pro2_rx pro2_rx;
static uint8_t pro2_user_calibration[PRO2_USER_CAL_SIZE];
static bool pro2_cal_save_pending;
extern int bt_settings_set_bin(const char *key,const uint8_t *data,size_t len);
extern int bt_settings_get_bin(const char *key,uint8_t *data,size_t expected,size_t *actual);
static int pro2_vendor_request(uint8_t busid, struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
    (void)busid;
    if(current_pro2_mode) {
        const uint8_t command[4]={0xee,setup->bmRequestType,0,setup->bRequest};
        host_trace_command(&host_trace,command,sizeof(command));
    }
    if(!current_pro2_mode || !pro2_control(&pro2,setup->bmRequestType,setup->bRequest,
            setup->wValue,setup->wIndex,setup->wLength,pro2_control_reply,len)) return -1;
    *data=pro2_control_reply;return 0;
}
static struct usbd_interface xbox_intf;
static struct usbd_endpoint xbox_config_ep;
static uint8_t xbox_rumble[8]={0,8};
static uint8_t current_usb_mode;
static volatile uint32_t pro_output_count;
static volatile uint32_t input_sent_count;
static volatile uint32_t pro_reply_count;
static volatile uint32_t controller_input_ms;
static volatile uint32_t sensor_samples, host_rumble_packets, host_rumble_ms, local_test_requests;
static struct switch_test local_test;
static volatile bool local_test_pending;
static volatile uint8_t local_test_pattern;
static volatile uint16_t local_test_duration;
static volatile uint32_t local_test_generation, local_test_epoch;
/* 0=dirty/unknown, 1=pending, 2=flash saved, 3=flash save failed. */
static volatile uint8_t config_save_status;
static volatile bool usb_configured = false;
static volatile bool pro_reset_pending;
static volatile uint32_t pro_generation;
typedef struct {
    uint8_t bytes[PRO2_COMMAND_MAX];
    uint32_t len;
    uint32_t generation;
} pro_output_entry_t;
static struct switch_pro pro;
static uint8_t pro_mac[6];
/* BL616's USB v2 driver maps IN/OUT of the same endpoint number to one
 * FIFO/VDMA channel. Keep 0x84 IN separate from 0x01 OUT (and 0x82 mic). */
#define GAMEPAD_IN_EP USB_GAMEPAD_EP_IN
static QueueHandle_t pro_output_queue;
static struct usbd_endpoint pro_ep_out;
static USB_NOCACHE_RAM_SECTION uint8_t pro_out_buf[64];
static uint8_t pro_latest[64];
static uint8_t pro_replies[16][64];
static volatile unsigned pro_reply_head, pro_reply_tail;

bool usb_gamepad_switch_mode(void) { return current_switch_mode; }
bool usb_gamepad_xbox_mode(void) { return current_xbox_mode; }
bool usb_gamepad_pro2_mode(void) { return current_pro2_mode; }
uint8_t usb_gamepad_current_mode(void) { return current_usb_mode; }
void usb_gamepad_on_bt_disconnect(void)
{
    local_test.pattern=0;local_test_pending=false;++local_test_epoch;
    if (current_xbox_mode) {
        uint8_t neutral[63] = {0};
        neutral[0]=neutral[1]=neutral[2]=neutral[3]=128; neutral[7]=8;
        usb_gamepad_send_raw_input(neutral);
        controller_input_ms=0;
        return;
    }
    if (!current_switch_mode && !current_pro2_mode) return;
    taskENTER_CRITICAL();
    switch_pro_disconnect(&pro);
    if(current_pro2_mode)pro2_disconnect(&pro2);
    taskEXIT_CRITICAL();
}
void usb_gamepad_switch_render(uint32_t ms, float gain, int8_t *stereo, unsigned frames)
{
    static float phases[2][2];
    struct switch_pro snapshot;
    taskENTER_CRITICAL();
    snapshot = pro;
    if(switch_test_active(&local_test,ms)) { snapshot=local_test.player;snapshot.rumble_ms=ms; }
    if (!usb_configured || pro_reset_pending) snapshot.vibration = false;
    taskEXIT_CRITICAL();
    for (unsigned c=0;c<2;c++) memcpy(snapshot.motor[c].phase, phases[c], sizeof(phases[c]));
    switch_pro_render(&snapshot, ms, gain, stereo, frames);
    for (unsigned c=0;c<2;c++) memcpy(phases[c], snapshot.motor[c].phase, sizeof(phases[c]));
}

static void pro_receive_isr(const uint8_t *data, uint32_t len)
{
    if (!len || len > PRO2_COMMAND_MAX || !pro_output_queue) return;
    /* Preserve actual length; the queue must not turn truncated packets valid. */
    pro_output_entry_t item={0};
    memcpy(item.bytes, data, len); item.len = len;
    item.generation = pro_generation;
    ++pro_output_count;
    host_trace_command(&host_trace,data,len);
    if(len>=10 && data[0]==0x10) { ++host_rumble_packets;host_rumble_ms=(uint32_t)(bflb_mtimer_get_time_us()/1000); }
    xQueueSendFromISR(pro_output_queue, &item, NULL);
}
static void xbox_receive_isr(const uint8_t *data, uint32_t len);
static void pro2_receive_rumble_isr(const uint8_t *data, uint32_t len);
static void xbox_stop_rumble_isr(void);
static void pro_out_handler(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    if (current_xbox_mode) xbox_receive_isr(pro_out_buf, nbytes);
    else if (current_pro2_mode) pro2_receive_rumble_isr(pro_out_buf, nbytes);
    else pro_receive_isr(pro_out_buf, nbytes);
    usbd_ep_start_read(busid, ep, pro_out_buf, current_xbox_mode ? 32 : sizeof(pro_out_buf));
}
static void pro2_bulk_try_send(void)
{
    if (!usb_configured || pro2_bulk_busy || pro2_reply_offset>=pro2_reply_len) return;
    unsigned n=pro2_reply_len-pro2_reply_offset;
    /* Submit the complete USB transfer. At HS, splitting an 80/96-byte
     * reply at 64 emits a short packet and prematurely ends the host read. */
    pro2_bulk_busy=true;
    if(usbd_ep_start_write(0,PRO2_BULK_IN,pro2_bulk_reply+pro2_reply_offset,n)<0) pro2_bulk_busy=false;
}
static void pro2_bulk_in_handler(uint8_t busid,uint8_t ep,uint32_t nbytes)
{
    (void)busid;(void)ep;
    pro2_reply_offset+=nbytes;
    if(pro2_reply_len && pro2_reply_offset>=pro2_reply_len) ++pro_reply_count;
    pro2_bulk_busy=false;pro2_bulk_try_send();
}
static void pro2_bulk_out_handler(uint8_t busid,uint8_t ep,uint32_t nbytes)
{
    if(nbytes==12 && pro2_bulk_out[0]==0x0c && pro2_bulk_out[1]==0x91 &&
       pro2_bulk_out[5]==4 && !pro2_bulk_out[6] && !pro2_bulk_out[7] &&
       ((pro2_bulk_out[3]==2 && !(pro2_bulk_out[8]&0x20)) ||
        ((pro2_bulk_out[3]==3 || pro2_bulk_out[3]==5) && (pro2_bulk_out[8]&0x20))))
        xbox_stop_rumble_isr();
    unsigned complete=pro2_rx_feed(&pro2_rx,pro2_bulk_out,nbytes);
    if(complete)pro_receive_isr(pro2_rx.data,complete);
    usbd_ep_start_read(busid,ep,pro2_bulk_out,usbd_get_port_speed(busid)==USB_SPEED_HIGH?512:64);
}

#if defined(BOARD_LCTECH_616)
  #ifdef FORCE_FS_MODE
    #define FIRMWARE_VERSION "LCT616-DS5 3.18"
  #else
    #define FIRMWARE_VERSION "LCT616-DS5 3.18H"
  #endif
#elif defined(BOARD_M0S_DOCK)
#define FIRMWARE_VERSION "M0S-DS5 3.5"
#else
#define FIRMWARE_VERSION "BL618-DS5 3.5"
#endif

#define USBD_MAX_POWER      250
#define USBD_LANGID         0x0409

/* Config(9) + Audio(186) + Gamepad(9+9+7) + Keyboard(9+9+7) = 245 */
#define USB_KBD_DESC_SIZE  25   /* intf(9) + HID(9) + EP_IN(7) */
#define USB_HID_ONLY_SIZE (9 + 9 + 7 + USB_KBD_DESC_SIZE)
#define USB_AUDIO_DESC_SIZE 186
#define USB_HID_CONFIG_SIZE (9 + USB_AUDIO_DESC_SIZE + USB_HID_ONLY_SIZE)
#define HID_REPORT_DESC_SIZE_DS  329
#define HID_REPORT_DESC_SIZE_DSE 445
#define KBD_REPORT_DESC_SIZE 138  /* Keyboard + Consumer + Mouse */

static bool current_dse_mode = false;

static volatile bool usb_config_save_pending = false;
static volatile bool usb_reset_pending = false;
static volatile bool usb_remap_save_pending  = false;
static volatile uint8_t usb_remap_save_profile = 0;
static uint8_t remap_read_profile = 0;
static bool first_usb_send_logged = false;

#define SET_REPORT_MAX_DATA    64
#define SET_REPORT_QUEUE_DEPTH 4

typedef struct {
    uint8_t  report_id;
    uint16_t len;
    bool     is_dse;
    uint8_t  data[SET_REPORT_MAX_DATA];
} set_report_entry_t;

static QueueHandle_t set_report_queue = NULL;

/* Pending feature GET request, deferred from ISR to task context.
 * 0 = no pending request. Written by ISR, consumed by process_deferred(). */
static volatile uint8_t pending_feature_rid = 0;

/* DualSense USB HID Report Descriptor (321 bytes) */
static const uint8_t hid_report_desc_ds[HID_REPORT_DESC_SIZE_DS] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop Ctrls) */
    0x09, 0x05,       /* Usage (Game Pad) */
    0xA1, 0x01,       /* Collection (Application) */

    /* Input Report 0x01 -------------------------------------------- */
    0x85, 0x01,       /*   Report ID (1) */
    0x09, 0x30,       /*   Usage (X)  — LX */
    0x09, 0x31,       /*   Usage (Y)  — LY */
    0x09, 0x32,       /*   Usage (Z)  — RX */
    0x09, 0x35,       /*   Usage (Rz) — RY */
    0x09, 0x33,       /*   Usage (Rx) — L2 trigger */
    0x09, 0x34,       /*   Usage (Ry) — R2 trigger */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00, /*   Logical Maximum (255) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x06,       /*   Report Count (6) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x06, 0x00, 0xFF, /*   Usage Page (Vendor 0xFF00) */
    0x09, 0x20,       /*   Usage (0x20) — counter byte */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x05, 0x01,       /*   Usage Page (Generic Desktop Ctrls) */
    0x09, 0x39,       /*   Usage (Hat switch) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x07,       /*   Logical Maximum (7) */
    0x35, 0x00,       /*   Physical Minimum (0) */
    0x46, 0x3B, 0x01, /*   Physical Maximum (315) */
    0x65, 0x14,       /*   Unit (Degrees) */
    0x75, 0x04,       /*   Report Size (4) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x42,       /*   Input (Data,Var,Abs,Null) */
    0x65, 0x00,       /*   Unit (None) */
    0x05, 0x09,       /*   Usage Page (Button) */
    0x19, 0x01,       /*   Usage Minimum (0x01) */
    0x29, 0x0F,       /*   Usage Maximum (0x0F) — 15 buttons */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x0F,       /*   Report Count (15) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x06, 0x00, 0xFF, /*   Usage Page (Vendor 0xFF00) */
    0x09, 0x21,       /*   Usage (0x21) — 13 vendor bits (padding+flags) */
    0x95, 0x0D,       /*   Report Count (13) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x06, 0x00, 0xFF, /*   Usage Page (Vendor 0xFF00) */
    0x09, 0x22,       /*   Usage (0x22) — sensor/touch/battery blob */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00, /*   Logical Maximum (255) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x34,       /*   Report Count (52) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */

    /* Output Report 0x02 (47 bytes) -------------------------------- */
    0x85, 0x02,       /*   Report ID (2) */
    0x09, 0x23,       /*   Usage (0x23) */
    0x95, 0x2F,       /*   Report Count (47) */
    0x91, 0x02,       /*   Output (Data,Var,Abs) */

    /* Feature Reports ---------------------------------------------- */
    0x85, 0x05,       /*   Report ID (5) — calibration */
    0x09, 0x33,
    0x95, 0x28,       /*   Report Count (40) */
    0xB1, 0x02,
    0x85, 0x08,       /*   Report ID (8) */
    0x09, 0x34,
    0x95, 0x2F,       /*   Report Count (47) */
    0xB1, 0x02,
    0x85, 0x09,       /*   Report ID (9) — pairing info */
    0x09, 0x24,
    0x95, 0x13,       /*   Report Count (19) */
    0xB1, 0x02,
    0x85, 0x0A,       /*   Report ID (10) */
    0x09, 0x25,
    0x95, 0x1A,       /*   Report Count (26) */
    0xB1, 0x02,
    0x85, 0x0B,       /*   Report ID (11) */
    0x09, 0x41,
    0x95, 0x29,       /*   Report Count (41) */
    0xB1, 0x02,
    0x85, 0x0C,       /*   Report ID (12) */
    0x09, 0x42,
    0x95, 0x29,       /*   Report Count (41) */
    0xB1, 0x02,
    0x85, 0x20,       /*   Report ID (32) — firmware info */
    0x09, 0x26,
    0x95, 0x3F,       /*   Report Count (63) */
    0xB1, 0x02,
    0x85, 0x21,       /*   Report ID (33) */
    0x09, 0x27,
    0x95, 0x04,       /*   Report Count (4) */
    0xB1, 0x02,
    0x85, 0x22,       /*   Report ID (34) */
    0x09, 0x40,
    0x95, 0x3F,       /*   Report Count (63) */
    0xB1, 0x02,
    0x85, 0x80,       /*   Report ID (128) */
    0x09, 0x28,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0x81,       /*   Report ID (129) */
    0x09, 0x29,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0x82,       /*   Report ID (130) */
    0x09, 0x2A,
    0x95, 0x09,       /*   Report Count (9) */
    0xB1, 0x02,
    0x85, 0x83,       /*   Report ID (131) */
    0x09, 0x2B,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0x84,       /*   Report ID (132) */
    0x09, 0x2C,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0x85,       /*   Report ID (133) */
    0x09, 0x2D,
    0x95, 0x02,       /*   Report Count (2) */
    0xB1, 0x02,
    0x85, 0xA0,       /*   Report ID (160) */
    0x09, 0x2E,
    0x95, 0x01,       /*   Report Count (1) */
    0xB1, 0x02,
    0x85, 0xE0,       /*   Report ID (224) */
    0x09, 0x2F,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xF0,       /*   Report ID (240) */
    0x09, 0x30,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xF1,       /*   Report ID (241) */
    0x09, 0x31,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xF2,       /*   Report ID (242) */
    0x09, 0x32,
    0x95, 0x0F,       /*   Report Count (15) */
    0xB1, 0x02,
    0x85, 0xF4,       /*   Report ID (244) */
    0x09, 0x35,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xF5,       /*   Report ID (245) */
    0x09, 0x36,
    0x95, 0x03,       /*   Report Count (3) */
    0xB1, 0x02,
    0x85, 0xF6,       /*   Report ID (246) */
    0x09, 0x37,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xF7,       /*   Report ID (247) */
    0x09, 0x38,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xF8,       /*   Report ID (248) */
    0x09, 0x39,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xF9,       /*   Report ID (249) */
    0x09, 0x3A,
    0x95, 0x3F,
    0xB1, 0x02,
    0x85, 0xFB,       /*   Report ID (251) — button remap table */
    0x09, 0x3C,
    0x95, 0x7F,       /*   Report Count (127) — 31 entries * 4 + header */
    0xB1, 0x02,

    0xC0,             /* End Collection */
};

/* DualSense Edge USB HID Report Descriptor (437 bytes)
 * Differences from DS: Output 0x02 count 63 (vs 47), Feature 0xF2 count 52
 * (vs 15), plus DSE-specific Feature Reports 0x60-0x65, 0x68, 0x70-0x7B. */
static const uint8_t hid_report_desc_dse[HID_REPORT_DESC_SIZE_DSE] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,
    0x85, 0x01,
    0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x09, 0x33, 0x09, 0x34,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x06, 0x81, 0x02,
    0x06, 0x00, 0xFF, 0x09, 0x20, 0x95, 0x01, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x39,
    0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
    0x65, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x0F, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x0F, 0x81, 0x02,
    0x06, 0x00, 0xFF, 0x09, 0x21, 0x95, 0x0D, 0x81, 0x02,
    0x06, 0x00, 0xFF, 0x09, 0x22,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x34, 0x81, 0x02,
    /* Output Report 0x02 — 63 bytes (DSE) */
    0x85, 0x02, 0x09, 0x23, 0x95, 0x3F, 0x91, 0x02,
    /* Feature Reports (shared with DS) */
    0x85, 0x05, 0x09, 0x33, 0x95, 0x28, 0xB1, 0x02,
    0x85, 0x08, 0x09, 0x34, 0x95, 0x2F, 0xB1, 0x02,
    0x85, 0x09, 0x09, 0x24, 0x95, 0x13, 0xB1, 0x02,
    0x85, 0x0A, 0x09, 0x25, 0x95, 0x1A, 0xB1, 0x02,
    0x85, 0x0B, 0x09, 0x41, 0x95, 0x29, 0xB1, 0x02,
    0x85, 0x0C, 0x09, 0x42, 0x95, 0x29, 0xB1, 0x02,
    0x85, 0x20, 0x09, 0x26, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x21, 0x09, 0x27, 0x95, 0x04, 0xB1, 0x02,
    0x85, 0x22, 0x09, 0x40, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x80, 0x09, 0x28, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x81, 0x09, 0x29, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x82, 0x09, 0x2A, 0x95, 0x09, 0xB1, 0x02,
    0x85, 0x83, 0x09, 0x2B, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x84, 0x09, 0x2C, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x85, 0x09, 0x2D, 0x95, 0x02, 0xB1, 0x02,
    0x85, 0xA0, 0x09, 0x2E, 0x95, 0x01, 0xB1, 0x02,
    0x85, 0xE0, 0x09, 0x2F, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xF0, 0x09, 0x30, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xF1, 0x09, 0x31, 0x95, 0x3F, 0xB1, 0x02,
    /* Feature 0xF2 — 52 bytes in DSE (vs 15 in DS) */
    0x85, 0xF2, 0x09, 0x32, 0x95, 0x34, 0xB1, 0x02,
    0x85, 0xF4, 0x09, 0x35, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xF5, 0x09, 0x36, 0x95, 0x03, 0xB1, 0x02,
    /* DSE-specific Feature Reports */
    0x85, 0x60, 0x09, 0x41, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x61, 0x09, 0x42, 0xB1, 0x02,
    0x85, 0x62, 0x09, 0x43, 0xB1, 0x02,
    0x85, 0x63, 0x09, 0x44, 0xB1, 0x02,
    0x85, 0x64, 0x09, 0x45, 0xB1, 0x02,
    0x85, 0x65, 0x09, 0x46, 0xB1, 0x02,
    0x85, 0x68, 0x09, 0x47, 0xB1, 0x02,
    0x85, 0x70, 0x09, 0x48, 0xB1, 0x02,
    0x85, 0x71, 0x09, 0x49, 0xB1, 0x02,
    0x85, 0x72, 0x09, 0x4A, 0xB1, 0x02,
    0x85, 0x73, 0x09, 0x4B, 0xB1, 0x02,
    0x85, 0x74, 0x09, 0x4C, 0xB1, 0x02,
    0x85, 0x75, 0x09, 0x4D, 0xB1, 0x02,
    0x85, 0x76, 0x09, 0x4E, 0xB1, 0x02,
    0x85, 0x77, 0x09, 0x4F, 0xB1, 0x02,
    0x85, 0x78, 0x09, 0x50, 0xB1, 0x02,
    0x85, 0x79, 0x09, 0x51, 0xB1, 0x02,
    0x85, 0x7A, 0x09, 0x52, 0xB1, 0x02,
    0x85, 0x7B, 0x09, 0x53, 0xB1, 0x02,
    /* Dongle config Feature Reports (shared) */
    0x85, 0xF6, 0x09, 0x37, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xF7, 0x09, 0x38, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xF8, 0x09, 0x39, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xF9, 0x09, 0x3A, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xFB, 0x09, 0x3C, 0x95, 0x7F, 0xB1, 0x02,  /* button remap table (127B) */
    0xC0,
};

/* Multi-TLC HID report descriptor: Keyboard (Report ID 1) + Consumer Control (Report ID 2) + Mouse (Report ID 3) */
static const uint8_t kbd_report_desc[KBD_REPORT_DESC_SIZE] = {
    /* ── Collection 1: Keyboard (Report ID 1, 9 bytes total) ── */
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x06,       /* Usage (Keyboard) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x01,       /*   Report ID (1) */
    0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0,       /*   Usage Minimum (Left Control) */
    0x29, 0xE7,       /*   Usage Maximum (Right GUI) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x08,       /*   Report Count (8) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) — modifier byte */
    0x95, 0x01,       /*   Report Count (1) */
    0x75, 0x08,       /*   Report Size (8) */
    0x81, 0x01,       /*   Input (Const) — reserved byte */
    0x95, 0x06,       /*   Report Count (6) */
    0x75, 0x08,       /*   Report Size (8) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00, /*   Logical Maximum (255) */
    0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
    0x19, 0x00,       /*   Usage Minimum (0) */
    0x2A, 0xFF, 0x00, /*   Usage Maximum (255) */
    0x81, 0x00,       /*   Input (Data,Array) — 6 keycodes */
    0xC0,             /* End Collection */

    /* ── Collection 2: Consumer Control (Report ID 2, 1 byte bitmap) ── */
    0x05, 0x0C,       /* Usage Page (Consumer) */
    0x09, 0x01,       /* Usage (Consumer Control) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x02,       /*   Report ID (2) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x03,       /*   Report Count (3) — 3 bits: VolUp, VolDn, Mute */
    0x09, 0xE9,       /*   Usage (Volume Increment) — bit 0 */
    0x09, 0xEA,       /*   Usage (Volume Decrement) — bit 1 */
    0x09, 0xE2,       /*   Usage (Mute)             — bit 2 */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x95, 0x01,       /*   Report Count (1) */
    0x75, 0x05,       /*   Report Size (5) — padding */
    0x81, 0x01,       /*   Input (Const) */
    0xC0,             /* End Collection */

    /* ── Collection 3: Mouse (Report ID 3, 4 bytes: btns + X + Y + wheel) ── */
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x02,       /* Usage (Mouse) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x03,       /*   Report ID (3) */
    0x09, 0x01,       /*   Usage (Pointer) */
    0xA1, 0x00,       /*   Collection (Physical) */
    0x05, 0x09,       /*   Usage Page (Button) */
    0x19, 0x01,       /*   Usage Minimum (1) */
    0x29, 0x03,       /*   Usage Maximum (3) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x95, 0x03,       /*   Report Count (3) */
    0x75, 0x01,       /*   Report Size (1) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) — 3 buttons */
    0x95, 0x01,       /*   Report Count (1) */
    0x75, 0x05,       /*   Report Size (5) */
    0x81, 0x01,       /*   Input (Const) — padding */
    0x05, 0x01,       /*   Usage Page (Generic Desktop) */
    0x09, 0x30,       /*   Usage (X) */
    0x09, 0x31,       /*   Usage (Y) */
    0x15, 0x81,       /*   Logical Minimum (-127) */
    0x25, 0x7F,       /*   Logical Maximum (127) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x02,       /*   Report Count (2) */
    0x81, 0x06,       /*   Input (Data,Var,Rel) — X, Y */
    0x09, 0x38,       /*   Usage (Wheel) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x06,       /*   Input (Data,Var,Rel) — Wheel */
    0xC0,             /*   End Collection (Physical) */
    0xC0,             /* End Collection (Application) */
};

static uint8_t device_desc[] = {
    0x12,                    /* bLength */
    0x01,                    /* bDescriptorType: Device */
    0x00, 0x02,              /* bcdUSB: 2.00 */
    0x00,                    /* bDeviceClass */
    0x00,                    /* bDeviceSubClass */
    0x00,                    /* bDeviceProtocol */
    0x40,                    /* bMaxPacketSize0 */
    (USB_GAMEPAD_VID & 0xFF), (USB_GAMEPAD_VID >> 8),
    (USB_GAMEPAD_PID & 0xFF), (USB_GAMEPAD_PID >> 8),
    0x00, 0x01,              /* bcdDevice: 1.00 */
    0x01,                    /* iManufacturer */
    0x02,                    /* iProduct */
    0x00,                    /* iSerialNumber: none */
    0x01,                    /* bNumConfigurations */
};

#define DEVICE_DESC_PID_OFF         10   /* idProduct low byte in device_desc */

/* Byte offsets within config_desc for dynamic modification.
 * Audio desc = 186 bytes at offset 9, HID starts at 9+186 = 195.
 * Gamepad intf(9) at 195, HID desc(9) at 204, wDescriptorLength at byte 7 of HID = 211. */
#define AUDIO_DESC_OFFSET           9    /* audio descriptor starts after config header */
#define HID_SECTION_OFFSET          (AUDIO_DESC_OFFSET + USB_AUDIO_DESC_SIZE)  /* 195 */
#define CONFIG_DESC_WDLEN_OFF       (HID_SECTION_OFFSET + 9 + 7)  /* 211: gamepad HID wDescriptorLength */
#define BINTERVAL_GAMEPAD_EP_IN_OFF (HID_SECTION_OFFSET + 9 + 9 + 6) /* 219 */
#define BINTERVAL_GAMEPAD_EP_OUT_OFF (BINTERVAL_GAMEPAD_EP_IN_OFF + 7) /* 226 */
#define KBD_INTF_OFF  (BINTERVAL_GAMEPAD_EP_OUT_OFF + 1) /* 227: keyboard intf descriptor */
#define KBD_SUBCLASS_OFF (KBD_INTF_OFF + 6)  /* bInterfaceSubClass in kbd intf */
#define KBD_PROTOCOL_OFF (KBD_INTF_OFF + 7)  /* bInterfaceProtocol in kbd intf */

static uint8_t config_desc[USB_HID_CONFIG_SIZE] = {
    /* Configuration Descriptor (9 bytes) */
    0x09, 0x02,
    USB_HID_CONFIG_SIZE & 0xFF, (USB_HID_CONFIG_SIZE >> 8) & 0xFF,
    0x05,                    /* bNumInterfaces: AC + AS_SPK + AS_MIC + Gamepad + Kbd */
    0x01,                    /* bConfigurationValue */
    0x00,                    /* iConfiguration */
    0xE0,                    /* bmAttributes: self-powered + remote wakeup */
    USBD_MAX_POWER,          /* bMaxPower: 500mA */

    /* ---- Audio descriptors (194 bytes) injected at init ---- */
    /* Placeholder: filled by memcpy from usb_audio_get_desc() in init */
#define AUDIO_PLACEHOLDER_BYTES 186
    [AUDIO_DESC_OFFSET ... AUDIO_DESC_OFFSET + AUDIO_PLACEHOLDER_BYTES - 1] = 0,

    /* ---- Interface 2: DualSense Gamepad ---- */
    0x09, 0x04,
    USB_INTF_GAMEPAD,        /* bInterfaceNumber: 2 */
    0x00,                    /* bAlternateSetting */
    0x01,                    /* bNumEndpoints: IN only (OUT via EP0 SET_REPORT) */
    0x03,                    /* bInterfaceClass: HID */
    0x00,                    /* bInterfaceSubClass */
    0x00,                    /* bInterfaceProtocol */
    0x00,                    /* iInterface */

    /* HID Descriptor (Gamepad) */
    0x09, 0x21,
    0x11, 0x01,              /* bcdHID: 1.11 */
    0x00,                    /* bCountryCode */
    0x01,                    /* bNumDescriptors */
    0x22,                    /* bDescriptorType: Report */
    HID_REPORT_DESC_SIZE_DS & 0xFF, (HID_REPORT_DESC_SIZE_DS >> 8) & 0xFF,

    /* EP IN (Gamepad) */
    0x07, 0x05,
    USB_GAMEPAD_EP_IN,       /* bEndpointAddress */
    0x03,                    /* bmAttributes: Interrupt */
    USB_GAMEPAD_EP_MPS, 0x00,
    USB_GAMEPAD_INTERVAL_MS,

    /* ---- Interface 4: Keyboard (PS shortcut / remap / wake key) ---- */
    0x09, 0x04,
    USB_INTF_KBD,            /* bInterfaceNumber: 4 */
    0x00,                    /* bAlternateSetting */
    0x01,                    /* bNumEndpoints: IN only */
    0x03,                    /* bInterfaceClass: HID */
    0x01,                    /* bInterfaceSubClass: Boot Interface Subclass */
    0x01,                    /* bInterfaceProtocol: Keyboard — forces kbdhid.sys on Windows */
    0x00,                    /* iInterface */

    /* HID Descriptor (Keyboard) */
    0x09, 0x21,
    0x11, 0x01,              /* bcdHID: 1.11 */
    0x00,                    /* bCountryCode */
    0x01,                    /* bNumDescriptors */
    0x22,                    /* bDescriptorType: Report */
    KBD_REPORT_DESC_SIZE & 0xFF, (KBD_REPORT_DESC_SIZE >> 8) & 0xFF,

    /* EP IN (Keyboard) */
    0x07, 0x05,
    USB_KBD_EP_IN,           /* bEndpointAddress */
    0x03,                    /* bmAttributes: Interrupt */
    USB_KBD_EP_MPS, 0x00,
    USB_KBD_INTERVAL_MS,
};

/* ---- Advance-mode descriptor callbacks ---- */

static const uint8_t *desc_device_cb(uint8_t speed)
{
    (void)speed;
    device_desc[16] = config_get()->enable_usb_sn ? 0x03 : 0x00;
    return device_desc;
}

static const uint8_t *desc_config_cb(uint8_t speed)
{
    (void)speed;
    if (current_pro2_mode) return pro2_config_descriptor(speed == USB_SPEED_HIGH,false);
    if (current_switch_mode) {
        return switch_usb_config_descriptor(current_switch_mic, speed == USB_SPEED_HIGH, false, NULL);
    }
    if (current_xbox_mode) return xbox_config_descriptor(speed == USB_SPEED_HIGH, false);
    return config_desc;
}

static const uint8_t device_qualifier_desc[] = {
    0x0A,        /* bLength */
    0x06,        /* bDescriptorType: Device Qualifier */
    0x00, 0x02,  /* bcdUSB: 2.00 */
    0x00, 0x00, 0x00,
    0x40,        /* bMaxPacketSize0: 64 */
    0x01, 0x00,
};

static const uint8_t *desc_qualifier_cb(uint8_t speed)
{
    (void)speed;
    static uint8_t descriptor[sizeof(device_qualifier_desc)];
    memcpy(descriptor,device_qualifier_desc,sizeof(descriptor));
    memcpy(descriptor+4,device_desc+4,3);
    return descriptor;
}

static uint8_t other_speed_desc[USB_HID_CONFIG_SIZE];

static const uint8_t *desc_other_speed_cb(uint8_t speed)
{
    (void)speed;
    if (current_pro2_mode) return pro2_config_descriptor(speed != USB_SPEED_HIGH,true);
    if (current_switch_mode) {
        return switch_usb_config_descriptor(current_switch_mic, speed != USB_SPEED_HIGH, true, NULL);
    }
    if (current_xbox_mode) return xbox_config_descriptor(speed != USB_SPEED_HIGH, true);
    memcpy(other_speed_desc, config_desc, sizeof(other_speed_desc));
    other_speed_desc[1] = 0x07;
    uint16_t total = other_speed_desc[2] | (other_speed_desc[3] << 8);
    for (uint16_t i = 0; i + 2 < total && i + 2 < sizeof(other_speed_desc); ) {
        uint8_t len = other_speed_desc[i];
        if (len < 2) break;
        if (other_speed_desc[i + 1] == 0x05 && len >= 7) {
            uint8_t bmAttr = other_speed_desc[i + 3];
            if ((bmAttr & 0x03) == 0x01)
                other_speed_desc[i + 6] = 1;   /* ISO: FS bInterval=1 (1ms) */
            else if ((bmAttr & 0x03) == 0x03)
                other_speed_desc[i + 6] = other_speed_desc[i + 6]; /* INT: keep as-is */
        }
        i += len;
    }
    return other_speed_desc;
}

static char serial_str[24]; /* "xxxxxxxxxxxx xxxx" max 16 hex + nul */
static bool serial_init = false;

static const char *desc_string_cb(uint8_t speed, uint8_t index)
{
    (void)speed;
    switch (index) {
    case 0: return "\x09\x04";
    case 1: if (current_pro2_mode) return "Nintendo Co., Ltd.";
        if (current_xbox_mode) return "DS5 Link";
        return current_switch_mode ? "Nintendo Co., Ltd." : "Sony Interactive Entertainment";
    case 2: if (current_pro2_mode) return "Switch 2 Pro Controller";
        if (current_xbox_mode) return "DS5 Link Xbox + Audio";
        return current_switch_mode ? "Pro Controller" : current_dse_mode
                 ? "DualSense Edge Wireless Controller"
                 : "DualSense Wireless Controller";
    case 3:
        if (!serial_init) {
            uint8_t chipid[8];
            bflb_efuse_get_chipid(chipid);
            snprintf(serial_str, sizeof(serial_str),
                     "%02X%02X%02X%02X%02X%02X%02X%02X",
                     chipid[0], chipid[1], chipid[2], chipid[3],
                     chipid[4], chipid[5], chipid[6], chipid[7]);
            serial_init = true;
            LOG_INF("[USB] Serial: %s\n", serial_str);
        }
        return serial_str;
    default: return NULL;
    }
}

/* BOS descriptor: declare USB 2.0 Extension with LPM NOT supported.
 * Prevents Linux from attempting L1 power-state transitions. */
static const uint8_t bos_desc_raw[] = {
    /* BOS Header */
    0x05,                   /* bLength */
    0x0F,                   /* bDescriptorType: BOS */
    0x0C, 0x00,             /* wTotalLength: 12 */
    0x01,                   /* bNumDeviceCaps: 1 */

    /* USB 2.0 Extension Device Capability */
    0x07,                   /* bLength */
    0x10,                   /* bDescriptorType: DEVICE_CAPABILITY */
    0x02,                   /* bDevCapabilityType: USB 2.0 Extension */
    0x00, 0x00, 0x00, 0x00, /* bmAttributes: bit1=0 → LPM not supported */
};

static const struct usb_bos_descriptor bos_desc = {
    .string     = bos_desc_raw,
    .string_len = sizeof(bos_desc_raw),
};

static const struct usb_msosv1_descriptor xbox_msos = {
    .string=xbox_os_string, .vendor_code=0x20, .compat_id=xbox_compat_id,
};
static const uint8_t *pro2_property_table[2];
static const struct usb_msosv1_descriptor pro2_msos = {
    .string=xbox_os_string,.vendor_code=0x20,.compat_id=pro2_compat_id,
    .comp_id_property=pro2_property_table,.comp_id_property_count=2,
};
static struct usb_descriptor usb_desc = {
    .device_descriptor_callback          = desc_device_cb,
    .config_descriptor_callback          = desc_config_cb,
    .device_quality_descriptor_callback  = desc_qualifier_cb,
    .other_speed_descriptor_callback     = desc_other_speed_cb,
    .string_descriptor_callback          = desc_string_cb,
    .msosv1_descriptor                   = NULL,
    .msosv2_descriptor                   = NULL,
    .webusb_url_descriptor               = NULL,
    .bos_descriptor                      = NULL,
};

/* Gamepad interface / endpoints */
static struct usbd_interface hid_intf;
static struct usbd_endpoint  hid_ep_in;
/* EP OUT removed: output reports arrive via EP0 SET_REPORT to avoid
 * FIFO F2 sharing conflict with keyboard EP3 IN. */

/* Keyboard interface / endpoint */
static struct usbd_interface kbd_intf;
static struct usbd_endpoint  kbd_ep_in;

static volatile bool ep_in_busy = false;
static volatile bool kbd_ep_busy = false;
static volatile uint64_t kbd_ep_busy_since_us = 0;
static bool kbd_registered = false;
static usb_gamepad_output_cb_t output_callback = NULL;
static void pro2_receive_rumble_isr(const uint8_t *data,uint32_t len)
{
    uint8_t ds[48];++pro_output_count;
    if(pro2_rumble(&pro2,data,len,ds)) {
        ++host_rumble_packets;host_rumble_ms=(uint32_t)(bflb_mtimer_get_time_us()/1000);
        if(output_callback) output_callback(ds,sizeof(ds));
    }
}
static void xbox_receive_isr(const uint8_t *data, uint32_t len)
{
    uint8_t report[48];
    ++pro_output_count;
    if (xbox_output(data, len, report)) {
        memcpy(xbox_rumble, data, sizeof(xbox_rumble));
        if (!usb_audio_stream_open() && output_callback)
            output_callback(report, sizeof(report));
    }
}
void usb_gamepad_audio_stream_changed(bool active)
{
    if (!current_xbox_mode || !output_callback) return;
    const uint8_t stop[8]={0,8};
    uint8_t report[48];
    if (xbox_output(active ? stop : xbox_rumble, 8, report))
        output_callback(report, sizeof(report));
}
static void xbox_stop_rumble_isr(void)
{
    if (!current_xbox_mode && !current_pro2_mode) return;
    const uint8_t stop[8]={0,8,0,0,0,0,0,0};
    memcpy(xbox_rumble, stop, sizeof(xbox_rumble));
    uint8_t report[48];
    if (xbox_output(stop, sizeof(stop), report) && output_callback)
        output_callback(report, sizeof(report));
}
static void xbox_config_handler(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)busid; (void)ep; (void)nbytes; /* Features use EP0 only. */
}

/* Suspend/resume hooks for wake module */
static void (*hook_suspend)(void)    = NULL;
static void (*hook_resume)(void)     = NULL;
static void (*hook_configured)(void) = NULL;

static USB_NOCACHE_RAM_SECTION uint8_t usb_in_buf[64];
static USB_NOCACHE_RAM_SECTION uint8_t kbd_buf[USB_KBD_EP_MPS];

static volatile uint8_t pending_payload[DS5_USB_INPUT_PAYLOAD_LEN];
static volatile bool    pending_active = false;
static bool ds_fixed_1000_hz;
static ATTR_TCM_CONST_SECTION const uint8_t ds_neutral_payload[DS5_USB_INPUT_PAYLOAD_LEN] = {
    [0] = 127, [1] = 127, [2] = 127, [3] = 127,
    [DS5_DPAD_BYTE] = DS5_DPAD_NONE,
    [32] = 0x80, [36] = 0x80, /* Both touch contacts inactive. */
};

static inline bool ds_fixed_input_stream(void)
{
    return ds_fixed_1000_hz && !current_switch_mode && !current_pro2_mode &&
           !current_xbox_mode;
}

ATTR_TCM_SECTION
static void try_send_pending(void)
{
    if (current_switch_mode || current_pro2_mode) {
        if (!usb_configured || ep_in_busy) return;
        bool reply = current_switch_mode && pro_reply_tail != pro_reply_head;
        if (!reply && !pending_active) return;
        memcpy(usb_in_buf, reply ? pro_replies[pro_reply_tail] : pro_latest, 64);
        ep_in_busy = true;
        if (usbd_ep_start_write(0, GAMEPAD_IN_EP, usb_in_buf, 64) < 0) {
            ep_in_busy = false;
        } else {
            ++input_sent_count;
            if (reply) { ++pro_reply_count; pro_reply_tail = (pro_reply_tail + 1) % 16; }
            else pending_active = false;
        }
        return;
    }
    if ((!pending_active && !ds_fixed_input_stream()) || !usb_configured || ep_in_busy)
         return;
    if (current_xbox_mode) {
        xbox_input((const uint8_t *)pending_payload, usb_in_buf);
        ep_in_busy = true;
        if (usbd_ep_start_write(0, GAMEPAD_IN_EP, usb_in_buf, 20) < 0) ep_in_busy=false;
        else { pending_active=false; ++input_sent_count; }
        return;
    }
    usb_in_buf[0] = DS5_USB_REPORT_ID_INPUT;
    /* The 1 ms interrupt endpoint paces submissions. The completion handler
     * rearms it with the newest Bluetooth state, or neutral before pairing. */
    memcpy(usb_in_buf + 1, pending_active ? (const void *)pending_payload : ds_neutral_payload,
           DS5_USB_INPUT_PAYLOAD_LEN);
    ep_in_busy = true;
    int ret = usbd_ep_start_write(0, USB_GAMEPAD_EP_IN, usb_in_buf, 64);
    if (ret >= 0) ++input_sent_count;
    if (ret < 0) {
        ep_in_busy = false;
    } else if (!first_usb_send_logged) {
        first_usb_send_logged = true;
        LOG_INF("[USB] First input: [%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x]\n",
               usb_in_buf[0], usb_in_buf[1], usb_in_buf[2], usb_in_buf[3],
               usb_in_buf[4], usb_in_buf[5], usb_in_buf[6], usb_in_buf[7],
               usb_in_buf[8], usb_in_buf[9]);
    }
}

ATTR_TCM_SECTION
static void hid_ep_in_handler(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)busid; (void)ep; (void)nbytes;
    ep_in_busy = false;
    try_send_pending();
}

static void kbd_ep_in_handler(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)busid; (void)ep; (void)nbytes;
    kbd_ep_busy = false;
    kbd_ep_busy_since_us = 0;
}

static void usbd_event_handler(uint8_t busid, uint8_t event)
{
    switch (event) {
    case USBD_EVENT_CONFIGURED:
        usb_configured = true;
        host_trace.bytes[4]|=1;
        ep_in_busy = false;
        kbd_ep_busy = false;
        if (current_switch_mode || current_xbox_mode || current_pro2_mode)
            usbd_ep_start_read(busid, current_xbox_mode ? XBOX_EP_OUT : 0x01, pro_out_buf, current_xbox_mode ? 32 : 64);
        if(current_pro2_mode) usbd_ep_start_read(busid,PRO2_BULK_OUT,pro2_bulk_out,usbd_get_port_speed(busid)==USB_SPEED_HIGH?512:64);
        if (current_xbox_mode) {
            uint8_t neutral[63]={0};
            neutral[0]=neutral[1]=neutral[2]=neutral[3]=128; neutral[7]=8;
            memcpy((void *)pending_payload,neutral,63);
            pending_active=true; try_send_pending();
        }
        if (ds_fixed_input_stream())
            try_send_pending();
        LOG_INF("[USB-EVT] CONFIGURED — host enumeration complete!\n");
        if (hook_configured)
            hook_configured();
        break;
    case USBD_EVENT_RESET:
        local_test.pattern=0;local_test_pending=false;++local_test_epoch;
        xbox_stop_rumble_isr();
        usb_configured = false;
        ep_in_busy = false;
        kbd_ep_busy = false;
        first_usb_send_logged = false;
        if (current_switch_mode || current_pro2_mode) {
            ++pro_generation;
            pro_reset_pending = true;
            pro_reply_head = pro_reply_tail = 0;
            pro2_bulk_busy=false;pro2_reply_len=pro2_reply_offset=0;
            memset(&pro2_rx,0,sizeof(pro2_rx));
            pending_active = false;
            pro_output_entry_t discarded;
            while (pro_output_queue && xQueueReceiveFromISR(pro_output_queue, &discarded, NULL) == pdTRUE) {}
        }
        usb_audio_stop();
        usb_audio_mic_stop();
        audio_set_mic_active(false);
        audio_reset_encoder();
        LOG_INF("[USB-EVT] RESET — host detected device, bus reset sent\n");
        break;
    case USBD_EVENT_SUSPEND:
        local_test.pattern=0;local_test_pending=false;++local_test_epoch;
        xbox_stop_rumble_isr();
        usb_configured = false;
        ep_in_busy = false;
        kbd_ep_busy = false;
        usb_audio_stop();
        usb_audio_mic_stop();
        audio_set_mic_active(false);
        LOG_INF("[USB-EVT] SUSPEND\n");
        if (hook_suspend)
            hook_suspend();
        break;
    case USBD_EVENT_RESUME:
        usb_configured = true;
        ep_in_busy = false;
        kbd_ep_busy = false;
        LOG_INF("[USB-EVT] RESUME\n");
        if (hook_resume)
            hook_resume();
        if (ds_fixed_input_stream())
            try_send_pending();
        break;
    case USBD_EVENT_CONNECTED:
        LOG_INF("[USB-EVT] CONNECTED (VBUS detected)\n");
        break;
    case USBD_EVENT_DISCONNECTED:
        local_test.pattern=0;local_test_pending=false;++local_test_epoch;
        xbox_stop_rumble_isr();
        usb_configured = false;
        LOG_INF("[USB-EVT] DISCONNECTED (VBUS lost)\n");
        break;
    case USBD_EVENT_SET_REMOTE_WAKEUP:
        LOG_INF("[USB-EVT] SET_REMOTE_WAKEUP\n");
        break;
    case USBD_EVENT_CLR_REMOTE_WAKEUP:
        LOG_INF("[USB-EVT] CLR_REMOTE_WAKEUP\n");
        break;
    default:
        LOG_INF("[USB-EVT] UNKNOWN event=%d\n", event);
        break;
    }
}

void usb_gamepad_set_dse_mode(bool dse)
{
    current_dse_mode = dse;

    uint16_t pid = dse ? DS5_EDGE_PID : DS5_PID;
    device_desc[DEVICE_DESC_PID_OFF]     = pid & 0xFF;
    device_desc[DEVICE_DESC_PID_OFF + 1] = (pid >> 8) & 0xFF;

    uint16_t rdl = dse ? HID_REPORT_DESC_SIZE_DSE : HID_REPORT_DESC_SIZE_DS;
    config_desc[CONFIG_DESC_WDLEN_OFF]     = rdl & 0xFF;
    config_desc[CONFIG_DESC_WDLEN_OFF + 1] = (rdl >> 8) & 0xFF;

    LOG_INF("[USB] DSE mode: %s (PID=0x%04X, rdl=%u)\n",
           dse ? "Edge" : "Standard", pid, rdl);
}

ATTR_TCM_SECTION
void usb_gamepad_process_deferred(void)
{
    if(firmware_update_process()) { usb_gamepad_reboot();return; }
    if(firmware_update_busy())return;
    if (ds_fixed_input_stream() && usb_configured && !ep_in_busy) {
        taskENTER_CRITICAL();
        try_send_pending();
        taskEXIT_CRITICAL();
    }
    if((current_switch_mode || current_pro2_mode) && usb_configured && host_trace.bytes[3] &&
       host_trace_due(&host_trace,(uint32_t)(bflb_mtimer_get_time_us()/1000))) {
        uint8_t snapshot[HOST_TRACE_SIZE];
        taskENTER_CRITICAL();
        host_trace.bytes[5]=bt_hid_host_get_state()==BT_HID_STATE_CONNECTED;
        host_trace.bytes[6]=current_pro2_mode?pro2.mode:pro.mode;
        host_trace.bytes[7]=current_pro2_mode?pro2.streaming:pro.usb_stream;
        ds5_write_le32(host_trace.bytes+8,pro_output_count);
        ds5_write_le32(host_trace.bytes+12,input_sent_count);
        ds5_write_le32(host_trace.bytes+16,pro_reply_count);
        ds5_write_le32(host_trace.bytes+20,sensor_samples);
        memcpy(host_trace.bytes+48,pro.ds,10);
        ds5_write_le32(host_trace.bytes+58,(uint32_t)(bflb_mtimer_get_time_us()/1000)-host_trace.started);
        memcpy(snapshot,host_trace.bytes,sizeof(snapshot));++host_trace.saves;
        taskEXIT_CRITICAL();
        if(!bt_settings_set_bin("host_trace",snapshot,sizeof(snapshot)))
            memcpy(saved_host_trace,snapshot,sizeof(snapshot));
    }
    if(local_test_pending) {
        uint8_t pattern;uint16_t duration;uint32_t generation;
        taskENTER_CRITICAL();pattern=local_test_pattern;duration=local_test_duration;
        generation=local_test_generation;local_test_pending=false;taskEXIT_CRITICAL();
        struct switch_test candidate;
        uint32_t now=(uint32_t)(bflb_mtimer_get_time_us()/1000);
        if(switch_test_begin(&candidate,pattern,duration,now)) {
            taskENTER_CRITICAL();
            if(generation==local_test_epoch && usb_configured &&
               bt_hid_host_get_state()==BT_HID_STATE_CONNECTED) local_test=candidate;
            taskEXIT_CRITICAL();
        }
    }
    if(current_pro2_mode && pro_output_queue) {
        pro_output_entry_t item;
        taskENTER_CRITICAL();
        if(pro_reset_pending) {
            pro_reset_pending=false;switch_pro_init(&pro,pro_mac);pro2_init(&pro2);pro2_set_mac(&pro2,pro_mac);
            memcpy(pro2.user_calibration,pro2_user_calibration,PRO2_USER_CAL_SIZE);
        }
        if(!pro2_bulk_busy && pro2_reply_offset>=pro2_reply_len && xQueueReceive(pro_output_queue,&item,0)==pdTRUE) {
            if(item.generation==pro_generation) {
                pro2_reply_offset=0;
                pro2_reply_len=pro2_command(&pro2,item.bytes,item.len,pro2_bulk_reply);
                if(pro2.calibration_dirty) {
                    memcpy(pro2_user_calibration,pro2.user_calibration,PRO2_USER_CAL_SIZE);
                    pro2.calibration_dirty=false;pro2_cal_save_pending=true;
                }
            }
        }
        pro2_bulk_try_send();
        static uint32_t last_pro2_us;
        uint32_t us=(uint32_t)bflb_mtimer_get_time_us();
        if(pro2.streaming && (uint32_t)(us-last_pro2_us)>=4000) {
            pro2_report(&pro2,&pro,us,pro_latest);pending_active=true;last_pro2_us=us;
        }
        try_send_pending();
        uint8_t led_report[48];bool send_led=pro2_take_led(&pro2,led_report);
        taskEXIT_CRITICAL();
        if(send_led && output_callback)output_callback(led_report,sizeof(led_report));
        static uint32_t last_cal_save;
        if(pro2_cal_save_pending && (uint32_t)(us-last_cal_save)>1000000) {
            last_cal_save=us;
            if(!bt_settings_set_bin("pro2_cal",pro2_user_calibration,PRO2_USER_CAL_SIZE))pro2_cal_save_pending=false;
            else LOG_WRN("[PRO2] User calibration persistence failed; retrying\n");
        }
    }
    if (current_switch_mode && pro_output_queue) {
        if (pro_reset_pending) {
            taskENTER_CRITICAL();
            pro_reset_pending = false;
            switch_pro_init(&pro, pro_mac);
            taskEXIT_CRITICAL();
        }
        pro_output_entry_t item;
        uint8_t response[64];
        uint32_t ms = (uint32_t)(bflb_mtimer_get_time_us() / 1000);
        /* Stop draining before the reply ring fills: handshake replies take
         * precedence over periodic input and must never be overwritten. */
        while ((pro_reply_head + 1) % 16 != pro_reply_tail &&
               xQueueReceive(pro_output_queue, &item, 0) == pdTRUE) {
            taskENTER_CRITICAL();
            if (pro_reset_pending) {
                pro_reset_pending = false;
                switch_pro_init(&pro, pro_mac);
            }
            if (item.generation != pro_generation) { taskEXIT_CRITICAL(); continue; }
            unsigned n = switch_pro_output(&pro, item.bytes, item.len, ms, response);
            if (n) {
                memcpy(pro_replies[pro_reply_head], response, 64);
                pro_reply_head = (pro_reply_head + 1) % 16;
            }
            taskEXIT_CRITICAL();
        }
        taskENTER_CRITICAL();
        if(usb_configured && (pro_reply_head+1)%16!=pro_reply_tail && switch_pro_usb_announce(&pro,response)) {
            memcpy(pro_replies[pro_reply_head],response,64);pro_reply_head=(pro_reply_head+1)%16;
        }
        taskEXIT_CRITICAL();
        static uint32_t last_input_ms;
        if ((uint32_t)(ms - last_input_ms) >= 8 && (pro.usb_stream || pro.mode == 0x3f)) {
            taskENTER_CRITICAL();
            if (pro.mode == 0x3f) switch_pro_simple_report(&pro, pro_latest);
            else switch_pro_report(&pro, ms, pro_latest);
            pending_active = true;
            taskEXIT_CRITICAL();
            last_input_ms = ms;
        }
        taskENTER_CRITICAL(); try_send_pending(); taskEXIT_CRITICAL();
    }
    if (usb_reset_pending) {
        usb_reset_pending = false;
        if (config_save_status != 2) {
            config_save_status = config_save() ? 2 : 3;
            if (config_save_status == 3) { usb_config_save_pending = false; return; }
        }
        usb_config_save_pending = false;
        LOG_INF("[USB] CMD 0x03: USB reconnect via reset\n");
        usb_gamepad_reboot();
    }
    if (usb_config_save_pending) {
        usb_config_save_pending = false;
        config_save_status = config_save() ? 2 : 3;
        LOG_INF("[USB] CMD 0x02: config saved\n");
    }
    if (usb_remap_save_pending) {
        usb_remap_save_pending = false;
        remap_save_profile(usb_remap_save_profile);
        LOG_INF("[USB] Remap profile %d saved to flash\n", usb_remap_save_profile);
    }

    uint8_t frid = pending_feature_rid;
    if (frid != 0) {
        pending_feature_rid = 0;
        bt_hid_host_get_feature(frid);
        LOG_INF("[USB] Deferred GET_REPORT(Feature 0x%02x) → BT\n", frid);
    }

    set_report_entry_t entry;
    while (set_report_queue &&
           xQueueReceive(set_report_queue, &entry, 0) == pdTRUE) {
        LOG_INF("[USB] Deferred SET_REPORT(0x%02x) → BT, %u bytes%s\n",
               entry.report_id, entry.len, entry.is_dse ? " (DSE)" : "");
        bt_hid_host_set_feature_crc(entry.report_id, entry.data, entry.len);
    }
}

int usb_gamepad_init(usb_gamepad_output_cb_t output_cb)
{
    current_usb_mode = config_controller_mode();
    current_switch_mode = current_usb_mode == 3 || current_usb_mode == 4;
    current_xbox_mode = current_usb_mode == XBOX_MODE;
    current_pro2_mode = current_usb_mode == PRO2_MODE;
    current_switch_mic = config_controller_mode() == 4;
    host_trace_init(&host_trace,current_usb_mode,(uint32_t)(bflb_mtimer_get_time_us()/1000));
    size_t trace_size=0;
    if(bt_settings_get_bin("host_trace",saved_host_trace,sizeof(saved_host_trace),&trace_size) ||
       trace_size!=sizeof(saved_host_trace))memset(saved_host_trace,0,sizeof(saved_host_trace));
    if (current_switch_mode || current_pro2_mode) {
        uint8_t chip[8]; bflb_efuse_get_chipid(chip);
        memcpy(pro_mac, chip, 6); pro_mac[0] = (pro_mac[0] | 2) & 0xfe;
        switch_pro_init(&pro, pro_mac);
        pro_output_queue = xQueueCreate(16, sizeof(pro_output_entry_t));
        if (!pro_output_queue) return -1;
        device_desc[8] = 0x7e; device_desc[9] = 0x05;
        device_desc[10] = 0x09; device_desc[11] = 0x20;
        device_desc[12] = 0x08; /* r8 adds console-oriented startup handling */
    }
    if(current_pro2_mode) {
        pro2_init(&pro2);pro2_set_mac(&pro2,pro_mac);
        memset(pro2_user_calibration,0xff,PRO2_USER_CAL_SIZE);size_t cal_size=0;
        if(bt_settings_get_bin("pro2_cal",pro2_user_calibration,PRO2_USER_CAL_SIZE,&cal_size) || cal_size!=PRO2_USER_CAL_SIZE)
            memset(pro2_user_calibration,0xff,PRO2_USER_CAL_SIZE);
        memcpy(pro2.user_calibration,pro2_user_calibration,PRO2_USER_CAL_SIZE);
        device_desc[4]=0xef;device_desc[5]=2;device_desc[6]=1;
        device_desc[10]=0x69;device_desc[11]=0x20;device_desc[12]=4;device_desc[13]=2;
        pro2_property_table[1]=pro2_os_properties();usb_desc.msosv1_descriptor=&pro2_msos;
    }
    if (current_xbox_mode) {
        /* Composite identity: avoid the legacy whole-device Xbox driver
         * swallowing audio and configuration interfaces on Windows. */
        device_desc[4]=0xef; device_desc[5]=2; device_desc[6]=1;
        device_desc[8]=0x09; device_desc[9]=0x12;
        device_desc[10]=0x05; device_desc[11]=0xdb;
        device_desc[12]=0x05;
        usb_desc.msosv1_descriptor=&xbox_msos;
    }
    output_callback = output_cb;
    memset(usb_in_buf, 0, sizeof(usb_in_buf));
    memset(kbd_buf, 0, sizeof(kbd_buf));

    if (!set_report_queue)
        set_report_queue = xQueueCreate(SET_REPORT_QUEUE_DEPTH,
                                        sizeof(set_report_entry_t));

    LOG_INF("[USB-INIT] === USB Initialization Start ===\n");

    /* Inject audio descriptor bytes into config_desc */
    uint16_t audio_len;
    const uint8_t *audio_bytes = usb_audio_get_desc(&audio_len);
    memcpy(&config_desc[AUDIO_DESC_OFFSET], audio_bytes, audio_len);
    LOG_INF("[USB-INIT] Audio desc injected: %u bytes at offset %d\n",
           audio_len, AUDIO_DESC_OFFSET);

    /* Include keyboard interface ONLY when ps_shortcut needs to send key combos.
     * enable_wake now uses USB remote-wake signal only (F15 key removed) —
     * no keyboard interface needed. remap KBD type is disabled for now.
     * REMOTE-WAKEUP bit stays in bmAttributes when wake is enabled. */
    const bool need_kbd = !current_switch_mode && !current_xbox_mode && !current_pro2_mode && (remap_has_kbd_targets() ||
                          config_get()->ps_shortcut_enabled ||
                          (config_get()->tp_mode == 2 || config_get()->tp_mode == 3));
    const bool need_remote_wake = config_get()->enable_wake || need_kbd;
    if (need_kbd) {
        config_desc[KBD_SUBCLASS_OFF] = 0x00; /* No subclass (multi-TLC, not pure boot) */
        config_desc[KBD_PROTOCOL_OFF] = 0x00; /* None — keyboard + consumer control */
        LOG_INF("[USB-INIT] Keyboard+CC intf: INCLUDED\n");
        config_desc[7] = need_remote_wake ? 0xE0 : 0xC0;
        /* wTotalLength and bNumInterfaces stay at compiled-in max */
    } else {
        /* Shrink descriptor to exclude keyboard — adjust header only,
         * the trailing 25 bytes are simply invisible to the host. */
        uint16_t total = USB_HID_CONFIG_SIZE - USB_KBD_DESC_SIZE;
        config_desc[2] = total & 0xFF;
        config_desc[3] = (total >> 8) & 0xFF;
        config_desc[4] = 0x04; /* bNumInterfaces: AC + AS_SPK + AS_MIC + Gamepad */
        config_desc[7] = need_remote_wake ? 0xE0 : 0xC0;
        LOG_INF("[USB-INIT] Keyboard intf: EXCLUDED (wake=%d ps=%d)\n",
               config_get()->enable_wake, config_get()->ps_shortcut_enabled);
    }

    usbd_desc_register(0, &usb_desc);
    LOG_INF("[USB-INIT] Descriptors registered (dev=%uB, cfg=%uB)\n",
           (unsigned)sizeof(device_desc), (unsigned)sizeof(config_desc));

    /* Interface 0,1,2: Audio Control + Streaming OUT + Streaming IN */
    if (!current_switch_mode && !current_xbox_mode && !current_pro2_mode) usb_audio_register(0);
    if (current_xbox_mode) usb_audio_register_xbox_playback(0);
    LOG_INF("[USB-INIT] Audio interfaces registered\n");

    /* Interface 3: Gamepad — select descriptor based on DSE mode */
    const uint8_t *rd  = current_dse_mode ? hid_report_desc_dse : hid_report_desc_ds;
    uint16_t rd_len    = current_dse_mode ? sizeof(hid_report_desc_dse) : sizeof(hid_report_desc_ds);
    if (current_switch_mode) rd = switch_usb_hid_descriptor(&rd_len);
    if (current_pro2_mode) rd = pro2_hid_descriptor(&rd_len);
    if (current_xbox_mode) {
        usbd_add_interface(0, &xbox_intf);
        rd=xbox_hid_descriptor(&rd_len);
    }
    usbd_add_interface(0, usbd_hid_init_intf(0, &hid_intf, rd, rd_len));
    if(current_pro2_mode) { pro2_bulk_intf.vendor_handler=pro2_vendor_request;usbd_add_interface(0,&pro2_bulk_intf); }
    if (current_switch_mic) usb_audio_register_pro_mic(0);
    LOG_INF("[USB-INIT] Gamepad HID intf added (report_desc=%uB, DSE=%d)\n",
           rd_len, current_dse_mode);

    /* Interface 4: Keyboard — only register when needed (DS5Dongle style) */
    kbd_registered = need_kbd;
    if (need_kbd) {
        usbd_add_interface(0, usbd_hid_init_intf(
            0, &kbd_intf, kbd_report_desc, sizeof(kbd_report_desc)));
        LOG_INF("[USB-INIT] Keyboard HID intf added\n");
    }

    hid_ep_in.ep_addr = GAMEPAD_IN_EP;
    hid_ep_in.ep_cb = hid_ep_in_handler;
    usbd_add_endpoint(0, &hid_ep_in);
    if (current_xbox_mode) {
        xbox_config_ep.ep_addr=XBOX_CONFIG_EP; xbox_config_ep.ep_cb=xbox_config_handler;
        usbd_add_endpoint(0, &xbox_config_ep);
    }
    if (current_switch_mode || current_xbox_mode || current_pro2_mode) {
        pro_ep_out.ep_addr = current_xbox_mode ? XBOX_EP_OUT : 0x01;
        pro_ep_out.ep_cb = pro_out_handler;
        usbd_add_endpoint(0, &pro_ep_out);
    }
    if(current_pro2_mode) {
        pro2_bulk_out_ep.ep_addr=PRO2_BULK_OUT;pro2_bulk_out_ep.ep_cb=pro2_bulk_out_handler;
        pro2_bulk_in_ep.ep_addr=PRO2_BULK_IN;pro2_bulk_in_ep.ep_cb=pro2_bulk_in_handler;
        usbd_add_endpoint(0,&pro2_bulk_out_ep);usbd_add_endpoint(0,&pro2_bulk_in_ep);
    }


    if (need_kbd) {
        kbd_ep_in.ep_addr = USB_KBD_EP_IN;
        kbd_ep_in.ep_cb = kbd_ep_in_handler;
        usbd_add_endpoint(0, &kbd_ep_in);
    }
    LOG_INF("[USB-INIT] Endpoints: GP_IN=0x%02x KBD_IN=0x%02x (OUT via EP0)\n",
           USB_GAMEPAD_EP_IN, need_kbd ? USB_KBD_EP_IN : 0);

    /* Read registers BEFORE usbd_initialize */
    {
        volatile uint32_t *dev_ctl = (volatile uint32_t *)(USB_BASE + 0x100);
        volatile uint32_t *phy_tst = (volatile uint32_t *)(USB_BASE + 0x114);
        LOG_INF("[USB-INIT] PRE-init: DEV_CTL=0x%08lx PHY_TST=0x%08lx\n",
               (unsigned long)*dev_ctl, (unsigned long)*phy_tst);
    }

    LOG_INF("[USB-INIT] Calling usbd_initialize(0, 0x%08lx, handler)...\n",
           (unsigned long)USB_BASE);
    usbd_initialize(0, USB_BASE, usbd_event_handler);
    LOG_INF("[USB-INIT] usbd_initialize returned\n");

    /* Read registers AFTER usbd_initialize (before fixup) */
    {
        volatile uint32_t *dev_ctl = (volatile uint32_t *)(USB_BASE + 0x100);
        volatile uint32_t *phy_tst = (volatile uint32_t *)(USB_BASE + 0x114);
        LOG_INF("[USB-INIT] POST-init (raw): DEV_CTL=0x%08lx PHY_TST=0x%08lx\n",
               (unsigned long)*dev_ctl, (unsigned long)*phy_tst);
        LOG_INF("[USB-INIT]   GLINT_EN=%d CHIP_EN=%d FORCE_FS=%d UNPLUG=%d\n",
               (int)((*dev_ctl >> 2) & 1), (int)((*dev_ctl >> 5) & 1),
               (int)((*dev_ctl >> 9) & 1), (int)(*phy_tst & 1));
    }

    {
        volatile uint32_t *dev_ctl = (volatile uint32_t *)(USB_BASE + 0x100);
        uint32_t v = *dev_ctl;
        v |= (1 << 2);  /* USB_GLINT_EN_HOV */
        v &= ~(1 << 25); /* Clear USB_LPM_EN — refuse L1 power state */
        v &= ~(1 << 26); /* Clear USB_LPM_ACCEPT — NYET all LPM requests */
        *dev_ctl = v;
    }

    /* Final register state after fixup */
    {
        volatile uint32_t *pds_usb_ctl  = (volatile uint32_t *)(0x2000e000 + 0x500);
        volatile uint32_t *usb_dev_ctl  = (volatile uint32_t *)(USB_BASE + 0x100);
        volatile uint32_t *usb_phy_tst  = (volatile uint32_t *)(USB_BASE + 0x114);
        volatile uint32_t *usb_glb_int  = (volatile uint32_t *)(USB_BASE + 0x0C4);
        volatile uint32_t *usb_otg_csr  = (volatile uint32_t *)(USB_BASE + 0x080);

        LOG_INF("[USB-INIT] POST-fixup final state:\n");
        LOG_INF("[USB-INIT]   PDS_USB_CTL=0x%08lx\n", (unsigned long)*pds_usb_ctl);
        LOG_INF("[USB-INIT]   DEV_CTL=0x%08lx (GLINT_EN=%d CHIP_EN=%d FORCE_FS=%d)\n",
               (unsigned long)*usb_dev_ctl,
               (int)((*usb_dev_ctl >> 2) & 1), (int)((*usb_dev_ctl >> 5) & 1),
               (int)((*usb_dev_ctl >> 9) & 1));
        LOG_INF("[USB-INIT]   PHY_TST=0x%08lx (UNPLUG=%d) — expect 0\n",
               (unsigned long)*usb_phy_tst, (int)(*usb_phy_tst & 1));
        LOG_INF("[USB-INIT]   GLB_INT=0x%08lx OTG_CSR=0x%08lx\n",
               (unsigned long)*usb_glb_int, (unsigned long)*usb_otg_csr);
    }

    LOG_INF("[USB-INIT] === USB Ready. Waiting for host to send RESET ===\n");
#if USB_NATIVE_TYPEC
    LOG_INF("[USB-INIT] USB Type-C native — no wiring needed\n");
#else
    LOG_INF("[USB-INIT] If no [USB-EVT] RESET appears, check wiring:\n");
    LOG_INF("[USB-INIT]   Kit Pin 37 (USB_DM) -> cable D- (white)\n");
    LOG_INF("[USB-INIT]   Kit Pin 38 (USB_DP) -> cable D+ (green)\n");
    LOG_INF("[USB-INIT]   Kit Pin 21/22 (GND) -> cable GND (black)\n");
#endif
    return 0;
}

void usb_gamepad_set_suspend_hooks(void (*on_suspend)(void),
                                   void (*on_resume)(void),
                                   void (*on_configured)(void))
{
    hook_suspend    = on_suspend;
    hook_resume     = on_resume;
    hook_configured = on_configured;
}

void usb_gamepad_set_polling_rate(uint8_t mode)
{
    uint8_t interval;
    ds_fixed_1000_hz = mode == DS_POLL_FIXED_1000_HZ;
#ifdef FORCE_FS_MODE
    /* FS: bInterval = N ms (linear), USB polls 2x target for headroom */
    switch (mode) {
    case DS_POLL_250_HZ:        interval = 2; break;
    case DS_POLL_500_HZ:
    case DS_POLL_FIXED_1000_HZ: interval = 1; break;
    default: interval = 1; break;  /* FS 1ms = 1000Hz USB (BT-limited ~750Hz) */
    }
#else
    /* HS: bInterval = 2^(N-1) microframes */
    switch (mode) {
    case DS_POLL_250_HZ:        interval = 5; break;
    case DS_POLL_500_HZ:
    case DS_POLL_FIXED_1000_HZ: interval = 4; break; /* 8 microframes = 1 ms. */
    default: interval = 3; break;  /* HS 2^2=4µf  = 0.5ms → 2000Hz, effective ~750Hz */
    }
#endif
    config_desc[BINTERVAL_GAMEPAD_EP_IN_OFF]  = interval;
    config_desc[BINTERVAL_GAMEPAD_EP_OUT_OFF] = interval;
    LOG_INF("[USB] Polling rate: mode=%d bInterval=%d\n", mode, interval);
}

ATTR_TCM_SECTION
int usb_gamepad_send_raw_input(const uint8_t *payload)
{
    ++sensor_samples;
    controller_input_ms = (uint32_t)(bflb_mtimer_get_time_us()/1000);
    if (current_switch_mode || current_pro2_mode) {
        const uint8_t *cal; uint16_t cal_len;
        taskENTER_CRITICAL();
        switch_pro_input(&pro, payload);
        if (bt_hid_host_get_cached_feature(0x05, &cal, &cal_len))
            switch_pro_calibration(&pro, cal, cal_len);
        if(current_pro2_mode && bt_hid_host_get_state()==BT_HID_STATE_CONNECTED)
            pro2_input(&pro2,&pro,bt_hid_host_is_dse(),(uint32_t)bflb_mtimer_get_time_us());
        taskEXIT_CRITICAL();
        return 0;
    }
    taskENTER_CRITICAL();
    memcpy((void *)pending_payload, payload, DS5_USB_INPUT_PAYLOAD_LEN);
    pending_active = true;
    try_send_pending();
    taskEXIT_CRITICAL();
    return 0;
}

bool usb_gamepad_is_ready(void)
{
    return usb_configured && !ep_in_busy;
}


int usb_gamepad_send_kbd_report(const uint8_t *report, uint8_t len)
{
    if (!usb_configured || !kbd_registered || kbd_ep_busy)
        return -1;
    kbd_buf[0] = 0x01; /* Report ID 1 = Keyboard */
    uint8_t copy = (len > 8) ? 8 : len;
    memcpy(kbd_buf + 1, report, copy);
    if (copy < 8)
        memset(kbd_buf + 1 + copy, 0, 8 - copy);
    kbd_ep_busy = true;
    kbd_ep_busy_since_us = bflb_mtimer_get_time_us();
    int ret = usbd_ep_start_write(0, USB_KBD_EP_IN, kbd_buf, 9);
    if (ret < 0)
        kbd_ep_busy = false;
    return ret;
}

int usb_gamepad_send_consumer_report(uint16_t bits)
{
    if (!usb_configured || !kbd_registered || kbd_ep_busy)
        return -1;
    kbd_buf[0] = 0x02; /* Report ID 2 = Consumer Control */
    kbd_buf[1] = bits & 0xFF; /* bit0=VolUp, bit1=VolDn, bit2=Mute */
    kbd_ep_busy = true;
    kbd_ep_busy_since_us = bflb_mtimer_get_time_us();
    int ret = usbd_ep_start_write(0, USB_KBD_EP_IN, kbd_buf, 2);
    if (ret < 0)
        kbd_ep_busy = false;
    return ret;
}

int usb_gamepad_send_mouse_report(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel)
{
    if (!usb_configured || !kbd_registered || kbd_ep_busy)
        return -1;
    kbd_buf[0] = 0x03; /* Report ID 3 = Mouse */
    kbd_buf[1] = buttons;
    kbd_buf[2] = (uint8_t)dx;
    kbd_buf[3] = (uint8_t)dy;
    kbd_buf[4] = (uint8_t)wheel;
    kbd_ep_busy = true;
    kbd_ep_busy_since_us = bflb_mtimer_get_time_us();
    int ret = usbd_ep_start_write(0, USB_KBD_EP_IN, kbd_buf, 5);
    if (ret < 0)
        kbd_ep_busy = false;
    return ret;
}

bool usb_gamepad_kbd_ready(void)
{
    /* Timeout: if kbd_ep_busy has been set for >20ms without completion,
     * the host is not reading the endpoint. Force-clear to keep reporting. */
    if (kbd_ep_busy && kbd_ep_busy_since_us &&
        (bflb_mtimer_get_time_us() - kbd_ep_busy_since_us) > 20000ULL) {
        kbd_ep_busy = false;
        kbd_ep_busy_since_us = 0;
    }
    return usb_configured && kbd_registered && !kbd_ep_busy;
}

/* ---------- HID class request callbacks (Feature Report forwarding) ---------- */

/* +1 for Report ID prefix required by CherryUSB */
static uint8_t feature_resp_buf[FEATURE_DATA_MAX + 1];
static uint8_t kbd_idle_report[USB_KBD_EP_MPS];

static bool is_dongle_cmd(uint8_t report_id)
{
    return report_id >= 0xF6 && report_id <= 0xFC;
}

/*
 * Static fallback for DualSense feature reports 0x09/0x20/0x05.
 * Used when BT cache is empty (controller not yet connected) so that
 * the Linux hid-playstation driver can probe successfully.
 * Returns true if a fallback was provided.
 */
static bool ds5_feature_fallback(uint8_t report_id, uint8_t *buf, uint32_t *len)
{
    switch (report_id) {

    case DS5_FEATURE_REPORT_PAIRING: {
        /* Report 0x09 — Pairing info (20 bytes)
         * bytes[0]   = report ID
         * bytes[1:6] = controller BT MAC (placeholder)
         * bytes[7:19]= reserved */
        memset(buf, 0, 20);
        buf[0] = 0x09;
        buf[1] = 0x00; buf[2] = 0x05; buf[3] = 0xD5;
        buf[4] = 0xBE; buf[5] = 0x18; buf[6] = 0x61;
        *len = 20;
        return true;
    }

    case DS5_FEATURE_REPORT_FIRMWARE: {
        /* Report 0x20 — Firmware info (64 bytes)
         * bytes[0]     = report ID
         * bytes[24:27] = hw_version  (uint32 LE)
         * bytes[28:31] = fw_version  (uint32 LE)
         * bytes[44:45] = update_version (uint16 LE, >= 0x0215 for vibration_v2) */
        memset(buf, 0, 64);
        buf[0] = 0x20;
        buf[24] = 0x00; buf[25] = 0x02; buf[26] = 0x00; buf[27] = 0x00;
        buf[28] = 0x56; buf[29] = 0x02; buf[30] = 0x00; buf[31] = 0x00;
        buf[44] = 0x21; buf[45] = 0x02;
        *len = 64;
        return true;
    }

    case DS5_FEATURE_REPORT_CALIBRATION: {
        /* Report 0x05 — Calibration data (41 bytes)
         * Typical DualSense factory values; the kernel driver has
         * division-by-zero protection and will use its own defaults
         * if any denominator is zero. */
        memset(buf, 0, 41);
        buf[0] = 0x05;
        int16_t *cal = (int16_t *)(buf + 1);
        cal[0]  = 0;       /* gyro_pitch_bias */
        cal[1]  = 0;       /* gyro_yaw_bias   */
        cal[2]  = 0;       /* gyro_roll_bias  */
        cal[3]  = 8192;    /* gyro_pitch_plus  */
        cal[4]  = -8192;   /* gyro_pitch_minus */
        cal[5]  = 8192;    /* gyro_yaw_plus    */
        cal[6]  = -8192;   /* gyro_yaw_minus   */
        cal[7]  = 8192;    /* gyro_roll_plus   */
        cal[8]  = -8192;   /* gyro_roll_minus  */
        cal[9]  = 1024;    /* gyro_speed_plus  */
        cal[10] = -1024;   /* gyro_speed_minus */
        cal[11] = 8192;    /* acc_x_plus   */
        cal[12] = -8192;   /* acc_x_minus  */
        cal[13] = 8192;    /* acc_y_plus   */
        cal[14] = -8192;   /* acc_y_minus  */
        cal[15] = 8192;    /* acc_z_plus   */
        cal[16] = -8192;   /* acc_z_minus  */
        *len = 41;
        return true;
    }

    default:
        if (report_id >= 0x70 && report_id <= 0x7B) {
            /* DSE profile reports — return factory defaults (zeroed)
             * while BT-side prefetch is still in progress. */
            memset(buf, 0, 64);
            buf[0] = report_id;
            *len = 64;
            return true;
        }
        return false;
    }
}

ATTR_TCM_SECTION
void usbd_hid_get_report(uint8_t busid, uint8_t intf, uint8_t report_id,
                         uint8_t report_type, uint8_t **data, uint32_t *len)
{
    (void)busid;

    if(current_pro2_mode && report_type==1 && (report_id==5 || report_id==9)) {
        struct pro2_state snapshot=pro2;snapshot.mode=report_id;
        pro2_report(&snapshot,&pro,(uint32_t)bflb_mtimer_get_time_us(),feature_resp_buf);
        *data=feature_resp_buf;*len=64;return;
    }

    if (intf == USB_INTF_KBD) {
        memset(kbd_idle_report, 0, sizeof(kbd_idle_report));
        *data = kbd_idle_report;
        *len  = (report_id == 0x02) ? 1 : 8; /* CC=1B bitmap, Kbd=8B (no Report ID prefix) */
        return;
    }

    if (report_type != 0x03) {
        *len = 0;
        return;
    }

    /* Dongle config reports 0xF6-0xF9 */
    if (is_dongle_cmd(report_id)) {
        host_trace.pc=1;
        feature_resp_buf[0] = report_id;

        if (report_id == 0xF7) {
            struct config_body *cfg = config_get();
            uint16_t cfg_len = sizeof(struct config_body);
            if (cfg_len > FEATURE_DATA_MAX)
                cfg_len = FEATURE_DATA_MAX;
            memcpy(feature_resp_buf + 1, cfg, cfg_len);
            *data = feature_resp_buf;
            *len  = 1 + cfg_len;
            LOG_INF("[USB] GET_REPORT(0xF7) → config %u bytes\n", cfg_len);
        } else if (report_id == 0xF8) {
            uint16_t ver_len = strlen(FIRMWARE_VERSION " Pro-dev1 r19");
            if (ver_len > FEATURE_DATA_MAX)
                ver_len = FEATURE_DATA_MAX;
            memcpy(feature_resp_buf + 1, FIRMWARE_VERSION " Pro-dev1 r19", ver_len);
            *data = feature_resp_buf;
            *len  = 1 + ver_len;
            LOG_INF("[USB] GET_REPORT(0xF8) → firmware version\n");
        } else if (report_id == 0xF9) {
            extern int8_t bt_hid_host_get_cached_rssi(void);
            extern uint8_t get_battery_level(void);
            extern uint8_t get_battery_state(void);

            feature_resp_buf[1] = (uint8_t)bt_hid_host_get_cached_rssi();
            uint8_t aflags = 0x80;
            if(firmware_update_supported())aflags|=0x40;
            if (state_mgr_is_spk_active())        aflags |= 0x02;
            if (usb_audio_mic_is_active())         aflags |= 0x01;
            feature_resp_buf[2] = aflags;
            firmware_update_status(feature_resp_buf+3);
            feature_resp_buf[12] = get_battery_level();
            feature_resp_buf[13] = get_battery_state();
            *data = feature_resp_buf;
            /* Versioned diagnostic extension; the original first 13 payload
             * bytes remain compatible with existing local tools. */
            feature_resp_buf[14] = 0xd5;
            feature_resp_buf[15] = 2;
            feature_resp_buf[16] = current_usb_mode;
            feature_resp_buf[17] = bt_hid_host_get_state() == BT_HID_STATE_CONNECTED;
            feature_resp_buf[18] = current_pro2_mode ? pro2.mode : current_switch_mode ? pro.mode : current_xbox_mode ? 0 : 1;
            feature_resp_buf[19] = (usb_configured ? 1 : 0) |
                (usb_audio_mic_is_active() ? 2 : 0) | (audio_mic_active() ? 4 : 0) |
                (current_switch_mode && pro.vibration ? 8 : 0) |
                0x10; /* Firmware accepts the fixed 1000 Hz DS profile. */
            ds5_write_le32(feature_resp_buf+20, pro_output_count);
            ds5_write_le32(feature_resp_buf+24, input_sent_count);
            ds5_write_le32(feature_resp_buf+28, audio_mic_frame_count());
            if (current_switch_mode || current_pro2_mode) memcpy(feature_resp_buf+32, pro.ds, 10);
            else memcpy(feature_resp_buf+32, (const void *)pending_payload, 10);
            uint16_t peak = audio_mic_peak();
            feature_resp_buf[42] = peak & 255; feature_resp_buf[43] = peak >> 8;
            uint32_t age = controller_input_ms ?
                (uint32_t)(bflb_mtimer_get_time_us()/1000)-controller_input_ms : 0xffffffff;
            ds5_write_le32(feature_resp_buf+44, age);
            ds5_write_le32(feature_resp_buf+48, pro_reply_count);
            feature_resp_buf[52] = 63 | ((current_switch_mode || current_pro2_mode)?64:0);
            if(firmware_update_supported())feature_resp_buf[52]|=128;
            feature_resp_buf[53] = config_save_status;
            extern uint8_t get_last_disconnect_battery(void);
            extern uint8_t get_last_disconnect_battery_state(void);
            feature_resp_buf[54]=0xd9;
            feature_resp_buf[55]=bt_hid_host_last_disconnect_reason();
            feature_resp_buf[56]=get_last_disconnect_battery();
            feature_resp_buf[57]=get_last_disconnect_battery_state();
            ds5_write_le32(feature_resp_buf+58,bt_hid_host_disconnect_count());
            feature_resp_buf[62]=(uint8_t)bt_hid_host_get_state();feature_resp_buf[63]=1;
            *len = 64;
        } else if (report_id == 0xFA) {
            uint8_t *p=feature_resp_buf+1;memset(p,0,63);p[0]=0xa8;p[1]=1;
            uint32_t now=(uint32_t)(bflb_mtimer_get_time_us()/1000);
            bool connected=bt_hid_host_get_state()==BT_HID_STATE_CONNECTED;
            bool testing=switch_test_active(&local_test,now);
            uint8_t mode=current_pro2_mode?pro2.mode:pro.mode;
            bool imu=current_pro2_mode?(pro2.features&4)!=0:pro.imu;
            bool vibration=current_pro2_mode?(pro2.features&0x20)!=0:pro.vibration;
            uint32_t age=controller_input_ms?now-controller_input_ms:0xffffffff;
            p[2]=(connected?1:0)|(imu?2:0)|(vibration?4:0)|(testing?8:0)|
                ((connected && age<500)?16:0)|((mode==0x30||mode==5||(current_pro2_mode&&mode==9&&pro2.motion_valid))?32:0);
            p[3]=mode;p[4]=testing?local_test.pattern:0;
            if(connected) memcpy(p+5,pro.ds+15,12);
            uint8_t native[64];
            if(current_pro2_mode) {
                struct pro2_state snapshot=pro2;pro2_report(&snapshot,&pro,(uint32_t)bflb_mtimer_get_time_us(),native);
                if(snapshot.mode==5) memcpy(p+17,native+49,12);
                else if(pro2.motion_valid) {
                    for(unsigned i=0;i<3;i++) {
                        uint16_t a=(uint16_t)pro2.motion.accel[i],g=(uint16_t)pro2.motion.gyro_corrected[i];
                        p[17+i*2]=(uint8_t)a;p[18+i*2]=(uint8_t)(a>>8);
                        p[23+i*2]=(uint8_t)g;p[24+i*2]=(uint8_t)(g>>8);
                    }
                }
            } else { switch_pro_report(&pro,now,native);memcpy(p+17,native+13,12); }
            ds5_write_le32(p+29,age);ds5_write_le32(p+33,host_rumble_packets);
            ds5_write_le32(p+37,audio_haptic_packets_sent());
            ds5_write_le32(p+41,host_rumble_packets?now-host_rumble_ms:0xffffffff);
            ds5_write_le32(p+45,audio_haptic_packets_failed());ds5_write_le32(p+49,sensor_samples);
            ds5_write_le32(p+53,local_test_requests);ds5_write_le32(p+57,pro_output_count);
            uint16_t remain=(uint16_t)switch_test_remaining(&local_test,now);p[61]=(uint8_t)remain;p[62]=(uint8_t)(remain>>8);
            *data=feature_resp_buf;*len=64;
        } else if (report_id == 0xFC) {
            memcpy(feature_resp_buf+1,saved_host_trace,HOST_TRACE_SIZE);
            *data=feature_resp_buf;*len=64;
        } else if (report_id == 0xFB) {
            feature_resp_buf[0] = 0xFB;
            feature_resp_buf[1] = remap_get_active_profile();
            feature_resp_buf[2] = remap_read_profile;
            memcpy(feature_resp_buf + 3,
                   remap_get_profile_table(remap_read_profile),
                   REMAP_BTN_COUNT * sizeof(remap_entry_t));
            *data = feature_resp_buf;
            *len  = 3 + REMAP_BTN_COUNT * (int)sizeof(remap_entry_t);
            LOG_INF("[USB] GET_REPORT(0xFB) → profile %d (%d bytes)\n",
                    remap_read_profile, *len);
        } else {
            *len = 0;
        }
        return;
    }

    if (current_switch_mode || current_xbox_mode || current_pro2_mode) { *len = 0; return; }

    /* DSE profile reports (0x70-0x7B): NAK while prefetch in progress
     * so the PS Accessories app retries instead of caching empty data. */
    if (dse_is_profile_report(report_id) && !dse_profiles_ready()) {
        *len = 0;
        return;
    }

    /* DualSense Feature Reports — forwarded to/from BT */
    const uint8_t *cached;
    uint16_t cached_len;
    if (bt_hid_host_get_cached_feature(report_id, &cached, &cached_len)) {
        if (cached_len > FEATURE_DATA_MAX)
            cached_len = FEATURE_DATA_MAX;
        feature_resp_buf[0] = report_id;
        memcpy(feature_resp_buf + 1, cached, cached_len);
        *data = feature_resp_buf;
        *len  = 1 + cached_len;
        LOG_INF("[USB] GET_REPORT(Feature 0x%02x) → %u bytes from cache\n",
               report_id, cached_len);
    } else if (ds5_feature_fallback(report_id, feature_resp_buf, len)) {
        *data = feature_resp_buf;
        LOG_INF("[USB] GET_REPORT(Feature 0x%02x) → %u bytes from fallback\n",
               report_id, *len);
    } else {
        pending_feature_rid = report_id;
        *len = 0;
        LOG_INF("[USB] GET_REPORT(Feature 0x%02x) → not cached, deferred to task\n",
               report_id);
    }
}

ATTR_TCM_SECTION
void usbd_hid_set_report(uint8_t busid, uint8_t intf, uint8_t report_id,
                         uint8_t report_type, uint8_t *report,
                         uint32_t report_len)
{
    (void)busid;

    if (intf == USB_INTF_KBD) {
        return;
    }

    const uint8_t *payload = report;
    uint32_t payload_len = report_len;
    if (report_len > 0 && report[0] == report_id) {
        payload++;
        payload_len--;
    }

    if ((current_switch_mode || current_pro2_mode) && report_type == 0x02) {
        uint8_t packet[64];
        if (payload_len > 63) return;
        packet[0] = report_id; memcpy(packet + 1, payload, payload_len);
        if(current_pro2_mode) pro2_receive_rumble_isr(packet,payload_len+1);
        else pro_receive_isr(packet, payload_len + 1);
        return;
    }

    /* Dongle config command (0xF6 SET) */
    if (report_type == 0x03 && report_id == 0xF6 && payload_len > 0) {
        uint8_t cmd = payload[0];
        if(cmd>=0x20 && cmd<=0x24) { firmware_update_submit(payload,payload_len);return; }
        if(firmware_update_busy())return;
        if (cmd == 0x01 && payload_len > 1) {
            config_set(payload + 1, payload_len - 1);
            config_save_status = 0;
            audio_set_mic_active(usb_audio_mic_is_active());
            /* Enter or leave the fixed stream only after USB re-enumerates. */
            if (!ds_fixed_1000_hz && config_polling_mode() != DS_POLL_FIXED_1000_HZ)
                usb_gamepad_set_polling_rate(config_polling_mode());
            if (config_get()->lock_volume)
                state_mgr_restore_config_volume();
            LOG_INF("[USB] CMD 0x01: config updated\n");
        } else if (cmd == 0x02) {
            config_save_status = 1;
            usb_config_save_pending = true;
        } else if (cmd == 0x03) {
            usb_reset_pending = true;
        } else if(cmd==0x10 && payload_len>=4) {
            unsigned pattern=payload[1],duration=payload[2]|(unsigned)payload[3]<<8;
            if(pattern==0) { local_test.pattern=0;local_test_pending=false;++local_test_epoch; }
            else if(current_switch_mode && pattern<=3 && duration>=100 && duration<=1000 &&
                    bt_hid_host_get_state()==BT_HID_STATE_CONNECTED) {
                local_test_pattern=(uint8_t)pattern;local_test_duration=(uint16_t)duration;
                local_test_generation=++local_test_epoch;local_test_pending=true;++local_test_requests;
            }
        }
        return;
    }

    if(firmware_update_busy())return;
    /* Button remap command (0xFB SET) */
    if (report_type == 0x03 && report_id == 0xFB && payload_len > 0) {
        uint8_t cmd = payload[0];
        if (cmd == 0x01) {
            /* 0x01 [profile] [data...] — set remap for profile */
            if (payload_len >= 2 + REMAP_OLD_BTN_COUNT * (int)sizeof(remap_entry_t)) {
                uint8_t prof = payload[1];
                if (prof >= REMAP_PROFILE_COUNT) prof = 0;
                remap_set_profile(prof, payload + 2, (uint8_t)(payload_len - 2));
                usb_remap_save_profile = prof;
                usb_remap_save_pending = true;
                LOG_INF("[USB] CMD 0xFB/0x01: profile %d updated (%d bytes)\n", prof, payload_len - 2);
            } else if (payload_len >= 1 + REMAP_OLD_BTN_COUNT * (int)sizeof(remap_entry_t)) {
                /* backward compat: no profile byte → profile 0 */
                remap_set_profile(0, payload + 1, (uint8_t)(payload_len - 1));
                usb_remap_save_profile = 0;
                usb_remap_save_pending = true;
                LOG_INF("[USB] CMD 0xFB/0x01: profile 0 updated (compat)\n");
            }
        } else if (cmd == 0x02) {
            /* 0x02 [profile] — reset profile (optional byte) */
            uint8_t prof = (payload_len >= 2) ? payload[1] : remap_get_active_profile();
            if (prof >= REMAP_PROFILE_COUNT) prof = 0;
            remap_reset_profile(prof);
            usb_remap_save_profile = prof;
            usb_remap_save_pending = true;
            LOG_INF("[USB] CMD 0xFB/0x02: profile %d reset\n", prof);
        } else if (cmd == 0x03 && payload_len >= 2) {
            /* 0x03 [profile] — select profile to read on next GET_REPORT */
            remap_read_profile = payload[1] < REMAP_PROFILE_COUNT ? payload[1] : 0;
            LOG_INF("[USB] CMD 0xFB/0x03: read_profile → %d\n", remap_read_profile);
        } else if (cmd == 0x05 && payload_len >= 2) {
            /* 0x05 [profile] — switch active profile */
            uint8_t prof = payload[1];
            if (prof < REMAP_PROFILE_COUNT) {
                remap_switch_profile(prof);
                LOG_INF("[USB] CMD 0xFB/0x05: active profile → %d\n", prof);
            }
        }
        return;
    }

    if (current_switch_mode || current_xbox_mode || current_pro2_mode) return;

    /* DSE profile writes (0x60-0x62) and unlock (0x80) — forward + notify */
    if (report_type == 0x03 && payload_len > 0 &&
        (report_id == 0x60 || report_id == 0x61 ||
         report_id == 0x62 || report_id == 0x80)) {
        set_report_entry_t entry;
        entry.report_id = report_id;
        entry.is_dse    = true;
        entry.len = (payload_len <= SET_REPORT_MAX_DATA)
                        ? payload_len : SET_REPORT_MAX_DATA;
        memcpy(entry.data, payload, entry.len);
        BaseType_t ok = xQueueSendFromISR(set_report_queue, &entry, NULL);
        LOG_ISR("[USB-ISR] SET_REPORT(DSE 0x%02x) queued=%d len=%lu\n",
               report_id, (int)(ok == pdTRUE), (unsigned long)payload_len);
        dse_on_profile_write(report_id);
        return;
    }

    /* DS5Dongle only forwards DSE profile reports (0x60-0x62, 0x80) to BT.
     * All other Feature SET_REPORTs (0x08, 0x09 etc.) are dropped — forwarding
     * 0x08 (BT control) would cause the controller to power-off or re-pair. */
    if (report_type == 0x02 && payload_len > 0) {
        if (output_callback)
            output_callback(report, report_len);
    }
}

/* ---- USB soft plug/unplug via PHY UNPLUG bit ---- */

static volatile bool usb_rebooting;

void usb_gamepad_reboot(void)
{
    usb_rebooting = true;
    /* Let the command's control status stage complete before removing USB.
     * A CPU reset alone does not guarantee a host-visible detach; Windows can
     * otherwise keep the old HID handles, descriptors and gamepad driver. */
    vTaskDelay(pdMS_TO_TICKS(100));
    usb_soft_disconnect();
    usb_configured = false;
    vTaskDelay(pdMS_TO_TICKS(300));
    GLB_SW_System_Reset();
}

void usb_soft_disconnect(void)
{
    volatile uint32_t *phy_tst = (volatile uint32_t *)(USB_BASE + 0x114);
    *phy_tst |= 1u;
    LOG_INF("[USB] Soft disconnect (stealth)\n");
}

void usb_soft_connect(void)
{
    if (usb_rebooting) return;
    volatile uint32_t *phy_tst = (volatile uint32_t *)(USB_BASE + 0x114);
    *phy_tst &= ~1u;
    LOG_INF("[USB] Soft connect (stealth)\n");
}
