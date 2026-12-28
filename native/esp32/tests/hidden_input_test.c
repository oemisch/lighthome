// Actual transport-independent hidden prompt reader with a deterministic
// clock and synthetic, non-secret input. Never reads from a real terminal.
#include "../main/hidden_input.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {uint64_t at;int byte;} event_t;
typedef struct {const event_t *events;size_t count,index;uint64_t now;} fake_t;
static int read_byte(void *context,uint8_t *byte){
    fake_t *f=context;
    if(f->index==f->count||f->events[f->index].at>f->now)return 0;
    int value=f->events[f->index++].byte;
    if(value<0)return -1;
    *byte=(uint8_t)value;return 1;
}
static uint64_t now_ms(void *context){return ((fake_t*)context)->now;}
static void wait_ms(void *context){((fake_t*)context)->now++;}
static lh_hidden_result_t read(fake_t *f,char *out,size_t cap){
    const lh_hidden_reader_t io={f,read_byte,now_ms,wait_ms};
    memset(out,0xa5,cap);
    lh_hidden_result_t result=lh_hidden_read(&io,out,cap,10,30,3,7);
    if(result!=LH_HIDDEN_OK)for(size_t i=0;i<cap;i++)assert(out[i]==0);
    return result;
}
#define FAKE(events) ((fake_t){events,sizeof(events)/sizeof((events)[0]),0,0})
int main(void){
    char out[8];
    const event_t edited[]={{0,'a'},{0,'b'},{1,127},{1,'c'},{2,'\r'},{3,'\n'}};
    fake_t f=FAKE(edited);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_OK&&!strcmp(out,"ac")&&f.index==f.count&&f.now==6);
    const event_t empty[]={{0,'\n'}};f=FAKE(empty);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_OK&&out[0]==0);
    const event_t overflow[]={{0,'a'},{0,'b'},{0,'c'},{0,'d'},{0,8},{0,'\n'}};f=FAKE(overflow);
    assert(read(&f,out,4)==LH_HIDDEN_INVALID&&f.index==f.count);
    const event_t control[]={{0,'a'},{0,27},{0,'b'},{0,'\n'}};f=FAKE(control);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_INVALID);
    const event_t multi[]={{0,'a'},{0,'\n'},{2,'b'},{2,'\n'}};f=FAKE(multi);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_TRAILING&&f.index==f.count);
    const event_t cancelled[]={{0,'a'},{1,3},{1,'b'},{2,'\n'}};f=FAKE(cancelled);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_CANCELLED&&f.index==f.count);
    const event_t eof[]={{0,'a'},{1,4}};f=FAKE(eof);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_CANCELLED);
    const event_t broken[]={{0,'a'},{1,-1}};f=FAKE(broken);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_IO);
    const event_t idle[]={{0,'a'},{11,'b'},{11,'\r'}};f=FAKE(idle);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_TIMEOUT&&f.index==f.count&&f.now==14);
    const event_t long_line[]={{0,'a'},{9,'b'},{18,'c'},{27,'d'},{31,'\r'}};f=FAKE(long_line);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_TIMEOUT&&f.index==f.count&&f.now==34);
    // Continuous trailing input cannot keep the reader indefinitely busy.
    const event_t flood[]={{0,'\n'},{1,'a'},{2,'b'},{3,'c'},{4,'d'},{5,'e'},{6,'f'},{7,'g'},{8,'h'}};f=FAKE(flood);
    assert(read(&f,out,sizeof(out))==LH_HIDDEN_BUSY&&f.now==7);
    const lh_hidden_reader_t io={&f,read_byte,now_ms,wait_ms};
    assert(lh_hidden_discard(&io,3,7)==LH_HIDDEN_OK&&f.index==f.count&&f.now==11);
    memset(out,0xa5,sizeof(out));
    assert(lh_hidden_read(NULL,out,sizeof(out),10,30,3,7)==LH_HIDDEN_INVALID);
    for(size_t i=0;i<sizeof(out);i++)assert(!out[i]);
    puts("Hidden input: bounded, no accepted partial/invalid/trailing input; failure buffers wiped");
}
