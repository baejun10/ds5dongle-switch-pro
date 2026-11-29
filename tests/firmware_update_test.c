#include "firmware_update.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static uint8_t flash[8192], image[5001];
static unsigned activated, erased, writes;
static bool storage_ok=true;
static bool open_slot(uint32_t size) { return size<=sizeof(flash); }
static bool erase_slot(uint32_t offset) { ++erased;memset(flash+offset,255,4096);return storage_ok; }
static bool write_slot(uint32_t offset,const uint8_t *data,unsigned size)
{ assert(offset+size<=sizeof(flash));++writes;memcpy(flash+offset,data,size);return storage_ok; }
static bool read_slot(uint32_t offset,uint8_t *data,unsigned size)
{ assert(offset+size<=sizeof(flash));memcpy(data,flash+offset,size);return storage_ok; }
static bool activate_slot(uint32_t size) { assert(size==sizeof(image));++activated;return storage_ok; }
static const struct fw_update_io io={open_slot,erase_slot,write_slot,read_slot,activate_slot};
static void put32(uint8_t *p,uint32_t value) { for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(value>>(8*i)); }
static void begin(struct fw_update *s,uint32_t now)
{
    uint8_t p[16]={0x20,'D','S','5','U',1,1,1};put32(p+8,sizeof(image));
    put32(p+12,fw_update_crc(0xffffffffU,image,sizeof(image))^0xffffffffU);
    fw_update_command(s,&io,p,sizeof(p),now);
}
static void transfer(struct fw_update *s)
{
    while(s->state==FW_ERASING)fw_update_tick(s,&io,100);
    assert(s->state==FW_RECEIVING);
    for(unsigned offset=0;offset<sizeof(image);) {
        uint8_t p[63]={0x21};unsigned n=sizeof(image)-offset;if(n>57)n=57;
        put32(p+1,offset);p[5]=(uint8_t)n;memcpy(p+6,image+offset,n);
        fw_update_command(s,&io,p,sizeof(p),101);
        assert(s->received==offset+n && s->state==FW_RECEIVING);
        unsigned before=writes;
        fw_update_command(s,&io,p,sizeof(p),102); /* lost ACK */
        assert(s->received==offset+n && writes==before);
        offset+=n;
    }
}
static void verify(struct fw_update *s)
{
    const uint8_t command=0x22;fw_update_command(s,&io,&command,1,103);
    while(s->state==FW_VERIFYING)fw_update_tick(s,&io,104);
}
int main(void)
{
    for(unsigned i=0;i<sizeof(image);i++)image[i]=(uint8_t)(i*13);
    memcpy(image,"BFNP",4);memcpy(image+8,"FCFG",4);
    assert((fw_update_crc(0xffffffffU,(const uint8_t *)"123456789",9)^0xffffffffU)==0xcbf43926U);
    struct fw_update s={0};begin(&s,0);assert(s.state==FW_ERASING && !activated);
    transfer(&s);assert(erased==2 && !activated);verify(&s);assert(s.state==FW_READY && !activated);
    const uint8_t activate=0x24,cancel=0x23,finish=0x22;
    fw_update_command(&s,&io,&activate,1,105);assert(s.state==FW_COMMITTED && activated==1);
    fw_update_command(&s,&io,&activate,1,106);assert(activated==1);
    /* Truncation, interruption, corruption and wrong-order requests must
     * never activate the incomplete slot. The previous slot is untouched. */
    s=(struct fw_update){0};begin(&s,0);fw_update_command(&s,&io,&finish,1,1);assert(s.state&128);
    fw_update_command(&s,&io,&cancel,1,2);assert(s.state==FW_IDLE);
    begin(&s,3);transfer(&s);flash[4500]^=1;verify(&s);assert(s.state==(128|FW_CHECKSUM));
    fw_update_command(&s,&io,&activate,1,107);assert(activated==1);
    s=(struct fw_update){0};begin(&s,0);transfer(&s);flash[0]=0;verify(&s);assert(s.state==(128|FW_IMAGE));
    s=(struct fw_update){0};begin(&s,UINT32_MAX-100);fw_update_tick(&s,&io,0);assert(s.state==FW_ERASING);
    fw_update_tick(&s,&io,1);fw_update_tick(&s,&io,120002);assert(s.state==(128|FW_TIMEOUT));
    s=(struct fw_update){0};begin(&s,0);storage_ok=false;fw_update_tick(&s,&io,1);assert(s.state==(128|FW_STORAGE));storage_ok=true;
    uint8_t bad[16]={0x20,'D','S','5','U',2,1,1};put32(bad+8,sizeof(image));
    fw_update_command(&s,&io,bad,sizeof(bad),0);assert(s.state==(128|FW_BAD_REQUEST));assert(activated==1);
    s=(struct fw_update){0};begin(&s,0);while(s.state==FW_ERASING)fw_update_tick(&s,&io,1);
    uint8_t data[63]={0x21};put32(data+1,UINT32_MAX);data[5]=57;
    fw_update_command(&s,&io,data,sizeof(data),2);assert(s.state==(128|FW_ORDER));
    puts("USB firmware update: inactive writes, retry ACK, bounds, corruption, interruption and activation gate passed.");
    return 0;
}
