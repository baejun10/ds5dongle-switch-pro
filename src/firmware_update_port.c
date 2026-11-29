#include "firmware_update.h"
#include "board_config.h"
#include "bflb_boot2.h"
#include "bflb_flash.h"
#include "bflb_mtimer.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

static struct fw_update update;
static bflb_partition_config_t partition;
static uint32_t target_address, target_size;
static uint8_t request[63], published[9];
static unsigned request_size;
static volatile bool pending;

bool firmware_update_supported(void)
{
#if defined(BOARD_LCTECH_616) && !defined(CONFIG_USB_HS)
    return true;
#else
    return false;
#endif
}
static bool open_slot(uint32_t size)
{
    if(!firmware_update_supported() || bflb_boot2_get_active_entries(BOOT2_PARTITION_TYPE_FW,&partition))return false;
    /* Refuse unfamiliar layouts rather than risk config, keys or active code.
     * The released 4 MB layout reserves these two FW slots. */
    if(partition.activeIndex>1 || partition.Address[0]!=0x10000 || partition.Address[1]!=0x210000 ||
       partition.maxLen[0]!=0x200000 || partition.maxLen[1]!=0x168000)return false;
    unsigned inactive=1U-partition.activeIndex;
    target_address=partition.Address[inactive];target_size=partition.maxLen[inactive];
    return size<=target_size && ((size+4095U)&~4095U)<=target_size;
}
static bool erase_slot(uint32_t offset)
{ return offset<target_size && target_size-offset>=4096 && !bflb_flash_erase(target_address+offset,4096); }
static bool write_slot(uint32_t offset, const uint8_t *data, unsigned size)
{ return offset<=target_size && size<=target_size-offset && !bflb_flash_write(target_address+offset,(uint8_t *)data,size); }
static bool read_slot(uint32_t offset, uint8_t *data, unsigned size)
{ return offset<=target_size && size<=target_size-offset && !bflb_flash_read(target_address+offset,data,size); }
static bool activate_slot(uint32_t size)
{
    unsigned expected=1U-partition.activeIndex;
    partition.len=size;
    if(bflb_boot2_update_ptable(&partition))return false;
    /* Read back the alternate table before reporting activation complete. */
    pt_table_stuff_config tables[2];pt_table_entry_config entry;
    pt_table_id_type active=pt_table_get_active_partition_need_lock(tables);
    return active<PT_TABLE_ID_INVALID &&
        !pt_table_get_active_entries_by_id(&tables[active],PT_ENTRY_FW_CPU0,&entry) &&
        entry.active_index==expected && entry.len==size && entry.start_address[expected]==target_address;
}
static const struct fw_update_io io={open_slot,erase_slot,write_slot,read_slot,activate_slot};
void firmware_update_submit(const uint8_t *data, unsigned size)
{
    if(pending || size>sizeof(request))return;
    memcpy(request,data,size);request_size=size;pending=true;
}
void firmware_update_status(uint8_t out[9])
{
    memcpy(out,published,9);
    if(pending)out[0]=FW_PENDING;
}
bool firmware_update_busy(void)
{ return pending || fw_update_active(&update) || update.state==FW_COMMITTED; }
bool firmware_update_process(void)
{
    uint8_t packet[63];unsigned size=0;
    taskENTER_CRITICAL();
    if(pending) { size=request_size;memcpy(packet,request,size);pending=false; }
    taskEXIT_CRITICAL();
    uint32_t now=(uint32_t)(bflb_mtimer_get_time_us()/1000);
    if(size)fw_update_command(&update,&io,packet,size,now);
    fw_update_tick(&update,&io,now);
    uint8_t status[9];status[0]=update.state;
    for(unsigned i=0;i<4;i++) { status[1+i]=(uint8_t)(update.received>>(8*i));status[5+i]=(uint8_t)(update.total>>(8*i)); }
    taskENTER_CRITICAL();memcpy(published,status,9);taskEXIT_CRITICAL();
    return update.state==FW_COMMITTED;
}
