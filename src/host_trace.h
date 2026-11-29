#ifndef HOST_TRACE_H
#define HOST_TRACE_H
#include <stdint.h>
#include <string.h>

/* Fixed, versioned on-flash / WebHID payload. No addresses or pairing keys. */
#define HOST_TRACE_SIZE 63
struct host_trace { uint8_t bytes[HOST_TRACE_SIZE]; uint32_t started; unsigned saves; volatile int pc; };
static inline void host_trace_init(struct host_trace *t, uint8_t mode, uint32_t now)
{
    memset(t,0,sizeof(*t));t->bytes[0]=0xc8;t->bytes[1]=1;t->bytes[2]=mode;t->started=now;
}
static inline void host_trace_command(struct host_trace *t,const uint8_t *p,unsigned n)
{
    if(!n)return;
    memmove(t->bytes+27,t->bytes+24,21);
    t->bytes[24]=p[0];t->bytes[25]=n>1?p[1]:0;t->bytes[26]=n>3?p[3]:0;
    if(t->bytes[3]<255)++t->bytes[3];
}
static inline int host_trace_due(const struct host_trace *t,uint32_t now)
{
    /* At most two writes per boot. Configuration-tool sessions preserve the
     * console record; unplugging and returning to a PC must not erase it. */
    return !t->pc && t->saves<2 && (uint32_t)(now-t->started)>=(t->saves?30000u:8000u);
}
#endif
