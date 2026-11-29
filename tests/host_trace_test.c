#include "host_trace.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    struct host_trace t;host_trace_init(&t,6,0xfffffff0u);
    assert(!host_trace_due(&t,0x10));
    assert(host_trace_due(&t,0xfffffff0u+8000u));
    ++t.saves;assert(!host_trace_due(&t,0xfffffff0u+8000u));
    assert(host_trace_due(&t,0xfffffff0u+30000u));
    ++t.saves;assert(!host_trace_due(&t,60000));
    host_trace_init(&t,3,0);t.pc=1;assert(!host_trace_due(&t,30000));
    for(unsigned i=0;i<10;i++){uint8_t p[4]={(uint8_t)i,0x91,0,4};host_trace_command(&t,p,4);}
    assert(t.bytes[24]==9&&t.bytes[45]==2&&t.bytes[3]==10);
    uint8_t p=0x80;host_trace_command(&t,&p,1);
    assert(t.bytes[24]==0x80&&!t.bytes[25]&&!t.bytes[26]&&t.bytes[27]==9);
    puts("host trace tests passed");return 0;
}
