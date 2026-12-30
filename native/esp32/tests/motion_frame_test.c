#include "../main/motion_frame.h"
#include <assert.h>

int main(void){
    uint8_t f[128]={60,0x61,0x98,1,7,0,0,0,5,0,0x48,0x02,0xfd,0xff,4,0};
    uint16_t src=0;
    assert(lh_motion_mac(f,7,&src) && src==4);
    assert(!lh_motion_mac(f,6,&src));
    f[0]=18;
    assert(!lh_motion_mac(f,7,&src));
    f[0]=60;
    uint8_t child[8]={4};
    f[18]=0x28;
    assert(lh_motion_aux(f+10,49,child)==8);
    for(unsigned len=0;len<=26;len++)assert(!lh_motion_aux(f+10,len,child));
    f[11]=0x12;
    f[26]=0x28;
    assert(!lh_motion_aux(f+10,49,child));
    memcpy(f+18,child,8);
    assert(lh_motion_aux(f+10,49,child)==16);
    f[11]=0x10;
    assert(!lh_motion_aux(f+10,49,child));
    lh_motion_air_t r={0};
    uint8_t aps[]={0x0c,0x34,0x12,6,0,4,1,1,11,0x11,1,0x42,0,8,7,0,0};
    lh_motion_header_t h={0};
    for(size_t n=0;n<sizeof(aps);n++)lh_motion_header(&h,aps,n,0xfffd);
    lh_motion_header(&h,aps,sizeof(aps),0xfffd);
    assert(h.group==0x1234 && h.cluster==6 && h.profile==260 && h.source==1);
    assert(h.flags==0x11 && h.command==0x42 && h.destination==2);
    for(size_t n=0;n<sizeof(aps);n++)lh_motion_aps(&r,aps,n,1,0xfffd);
    lh_motion_aps(&r,aps,sizeof(aps),2,0xfffd);
    lh_motion_aps(&r,aps,sizeof(aps),1,0);
    aps[0]|=0x20;
    lh_motion_aps(&r,aps,sizeof(aps),1,0xfffd);
    assert(!r.count);
    aps[0]=0x0c;
    lh_motion_aps(&r,aps,sizeof(aps),1,0xfffd);
    lh_motion_aps(&r,aps,sizeof(aps),1,0xfffd);
    assert(r.count==1 && r.group==0x1234 && !r.ambiguous && r.ontime==1800);
    aps[10]++;
    lh_motion_aps(&r,aps,sizeof(aps),1,0xfffd);
    assert(r.count==2);
    aps[1]++;
    lh_motion_aps(&r,aps,sizeof(aps),1,0xfffd);
    assert(r.ambiguous && !r.group);
    r=(lh_motion_air_t){0};
    aps[1]=0;aps[2]=2;
    lh_motion_aps(&r,aps+1,sizeof(aps)-1,1,0);
    assert(r.count==1 && !r.group);
}
