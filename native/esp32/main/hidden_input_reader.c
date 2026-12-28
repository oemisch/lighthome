#include "hidden_input.h"

void lh_wipe(void *ptr,size_t len){
    volatile unsigned char *p=ptr;
    while(len--)*p++=0;
}

static lh_hidden_result_t settle(const lh_hidden_reader_t *reader,lh_hidden_result_t result,
    uint64_t quiet_ms,uint64_t drain_ms){
    uint64_t began=reader->now_ms(reader->context),last=began;
    uint8_t byte=0;
    unsigned burst=0;
    while(reader->now_ms(reader->context)-began<drain_ms){
        int n=reader->read_byte(reader->context,&byte);
        uint64_t now=reader->now_ms(reader->context);
        if(n<0){result=LH_HIDDEN_IO;goto done;}
        if(n==1){
            // CRLF is one line ending, not a second empty secret. Any other
            // queued byte after submission means an unsafe multiline paste.
            if(result==LH_HIDDEN_OK && byte!='\r' && byte!='\n')result=LH_HIDDEN_TRAILING;
            last=now;
            if(++burst==64){reader->wait(reader->context);burst=0;}
        }else{
            if(now-last>=quiet_ms)goto done;
            reader->wait(reader->context);
        }
    }
    result=LH_HIDDEN_BUSY;
done:
    lh_wipe(&byte,sizeof(byte));
    return result;
}

lh_hidden_result_t lh_hidden_discard(const lh_hidden_reader_t *reader,uint64_t quiet_ms,uint64_t drain_ms){
    if(!reader||!reader->read_byte||!reader->now_ms||!reader->wait||!quiet_ms||drain_ms<quiet_ms)return LH_HIDDEN_INVALID;
    // Ignoring all trailing bytes is intentional, including any newline.
    lh_hidden_result_t r=settle(reader,LH_HIDDEN_CANCELLED,quiet_ms,drain_ms);
    return r==LH_HIDDEN_CANCELLED?LH_HIDDEN_OK:r;
}

lh_hidden_result_t lh_hidden_read(const lh_hidden_reader_t *reader,char *out,size_t capacity,
    uint64_t idle_ms,uint64_t total_ms,uint64_t quiet_ms,uint64_t drain_ms){
    if(!out||!capacity)return LH_HIDDEN_INVALID;
    lh_wipe(out,capacity);
    if(!reader||!reader->read_byte||!reader->now_ms||!reader->wait||
       !idle_ms||!total_ms||!quiet_ms||drain_ms<quiet_ms)return LH_HIDDEN_INVALID;
    uint64_t began=reader->now_ms(reader->context),last=began;
    size_t pos=0;
    unsigned burst=0;
    bool valid=true;
    uint8_t byte=0;
    lh_hidden_result_t result=LH_HIDDEN_TIMEOUT;
    for(;;){
        uint64_t now=reader->now_ms(reader->context);
        if(now-began>=total_ms||now-last>=idle_ms)break;
        int n=reader->read_byte(reader->context,&byte);
        if(n<0){result=LH_HIDDEN_IO;break;}
        if(n!=1){reader->wait(reader->context);continue;}
        last=now;
        if(++burst==64){reader->wait(reader->context);burst=0;}
        if(byte==3||byte==4){result=LH_HIDDEN_CANCELLED;break;}
        if(byte=='\r'||byte=='\n'){result=valid?LH_HIDDEN_OK:LH_HIDDEN_INVALID;break;}
        if(byte==8||byte==127){if(pos)out[--pos]=0;continue;}
        if(byte<32||pos>=capacity-1){valid=false;continue;}
        out[pos++]=(char)byte;
    }
    lh_wipe(&byte,sizeof(byte));
    // Only keep the output alive if a complete valid line was accepted.
    if(result!=LH_HIDDEN_OK)lh_wipe(out,capacity);
    if(result!=LH_HIDDEN_IO)result=settle(reader,result,quiet_ms,drain_ms);
    if(result!=LH_HIDDEN_OK)lh_wipe(out,capacity);
    return result;
}
