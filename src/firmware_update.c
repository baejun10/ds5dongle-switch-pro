#include "firmware_update.h"
#include <string.h>

static uint32_t le32(const uint8_t *p)
{ return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static void fail(struct fw_update *s, enum fw_update_error error)
{ s->state=(uint8_t)(0x80U|(unsigned)error); }
bool fw_update_active(const struct fw_update *s)
{ return s->state>=FW_ERASING && s->state<=FW_READY; }
uint32_t fw_update_crc(uint32_t crc, const uint8_t *data, unsigned size)
{
    while(size--) {
        crc^=*data++;
        for(unsigned i=0;i<8;i++)crc=(crc>>1)^(0xedb88320U & (0U-(crc&1)));
    }
    return crc;
}
void fw_update_command(struct fw_update *s, const struct fw_update_io *io,
                       const uint8_t *p, unsigned n, uint32_t now)
{
    if(!n || s->state==FW_COMMITTED)return;
    s->touched_ms=now;
    if(p[0]==0x23) { memset(s,0,sizeof(*s));return; }
    if(p[0]==0x20) {
        /* Identity is deliberately limited to the released LCTech FS build.
         * Minimum is a boot header + image, maximum fits both FW slots. */
        if(n<16 || memcmp(p+1,"DS5U",4) || p[5]!=1 || p[6]!=1 || p[7]!=1) {
            fail(s,FW_BAD_REQUEST);return;
        }
        uint32_t total=le32(p+8);
        if(total<4096 || total>0x168000 || fw_update_active(s)) { fail(s,FW_BAD_REQUEST);return; }
        memset(s,0,sizeof(*s));s->total=total;s->expected_crc=le32(p+12);s->touched_ms=now;
        if(!io->open(total)) { fail(s,FW_UNSUPPORTED);return; }
        s->state=FW_ERASING;return;
    }
    if(p[0]==0x21) {
        if(s->state!=FW_RECEIVING || n<7) { fail(s,FW_ORDER);return; }
        uint32_t offset=le32(p+1);unsigned count=p[5];
        if(!count || count>57 || count>n-6 || offset>s->received ||
           offset>s->total || count>s->total-offset) { fail(s,FW_ORDER);return; }
        /* A lost acknowledgement may retransmit the preceding bytes. Accept
         * only identical, fully written data; never acknowledge a partial write. */
        if(offset<s->received) {
            uint8_t previous[57];
            if(count>s->received-offset || !io->read(offset,previous,count) ||
               memcmp(previous,p+6,count))fail(s,FW_ORDER);
            return;
        }
        if(!io->write(offset,p+6,count)) { fail(s,FW_STORAGE);return; }
        s->received+=count;return;
    }
    if(p[0]==0x22) {
        if(s->state!=FW_RECEIVING || s->received!=s->total) { fail(s,FW_ORDER);return; }
        s->verify_offset=0;s->crc=0xffffffffU;s->state=FW_VERIFYING;return;
    }
    if(p[0]==0x24) {
        if(s->state!=FW_READY) { fail(s,FW_ORDER);return; }
        if(!io->activate(s->total)) { fail(s,FW_STORAGE);return; }
        s->state=FW_COMMITTED;return;
    }
    fail(s,FW_BAD_REQUEST);
}
void fw_update_tick(struct fw_update *s, const struct fw_update_io *io, uint32_t now)
{
    if(fw_update_active(s) && (uint32_t)(now-s->touched_ms)>120000) { fail(s,FW_TIMEOUT);return; }
    if(s->state==FW_ERASING) {
        if(!io->erase(s->erase_offset)) { fail(s,FW_STORAGE);return; }
        s->erase_offset+=4096;
        s->touched_ms=now;
        if(s->erase_offset>=s->total)s->state=FW_RECEIVING;
    } else if(s->state==FW_VERIFYING) {
        uint8_t block[512];unsigned size=s->total-s->verify_offset;
        if(size>sizeof(block))size=sizeof(block);
        if(!io->read(s->verify_offset,block,size)) { fail(s,FW_STORAGE);return; }
        if(s->verify_offset==0 && (memcmp(block,"BFNP",4) || memcmp(block+8,"FCFG",4))) {
            fail(s,FW_IMAGE);return;
        }
        s->crc=fw_update_crc(s->crc,block,size);s->verify_offset+=size;s->touched_ms=now;
        if(s->verify_offset==s->total) {
            if((s->crc^0xffffffffU)!=s->expected_crc)fail(s,FW_CHECKSUM);
            else s->state=FW_READY;
        }
    }
}
