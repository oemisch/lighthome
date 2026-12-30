#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Standard short-address Zigbee frames only. Byte zero is the PHY length,
// including the two FCS bytes replaced by radio metadata on the C5.
static inline __attribute__((always_inline)) uint16_t lh_frame_u16(const uint8_t *p){
    return (uint16_t)p[0] | ((uint16_t)p[1]<<8);
}

static inline __attribute__((always_inline)) bool lh_motion_mac(const uint8_t *f,uint16_t pan,uint16_t *src){
    if(!f || f[0]<19 || f[0]>127 || (f[1]&0xcf)!=0x41 ||
       (f[2]&0xef)!=0x88 || lh_frame_u16(f+4)!=pan)return false;
    *src=lh_frame_u16(f+14);
    return *src && *src<0xfff8;
}

// Only accept data frames on this network using Zigbee's standard level 5
// security with an extended source nonce. Exclude source routes, multicast,
// unexpected extensions, and conflicting originator identities.
static inline __attribute__((always_inline)) size_t lh_motion_aux(const uint8_t *nwk,size_t len,const uint8_t source[8]){
    if(len<8)return 0;
    uint16_t fc=lh_frame_u16(nwk);
    if((fc&0xc73f)!=0x0208)return 0;
    size_t off=8;
    if(fc&0x0800)off+=8;
    if(fc&0x1000){
        if(len<off+8 || memcmp(nwk+off,source,8))return 0;
        off+=8;
    }
    if(len<=off+14+4 || (nwk[off]!=0x28 && nwk[off]!=0x2d))return 0;
    return off;
}

typedef struct {
    uint16_t count,group,ontime;
    uint8_t ctrl,tsn;
    bool ambiguous;
} lh_motion_air_t;

// Only authenticated network payloads enter this parser. Never dispatch
// a lamp command from a diagnostic frame or an inferred group.
static inline __attribute__((always_inline)) void lh_motion_aps(lh_motion_air_t *r,const uint8_t *p,size_t n,
                                  uint8_t endpoint,uint16_t destination){
    if(n<8 || (p[0]&0xa3)!=0)return;
    unsigned mode=(p[0]>>2)&3;
    unsigned i=mode==3?3:2;
    if(mode==1 || n!=i+14 || lh_frame_u16(p+i)!=6 || p[i+4]!=endpoint)return;
    uint16_t profile=lh_frame_u16(p+i+2);
    if(profile!=0x0104 && profile!=0xc05e)return;
    uint16_t group=mode==3?lh_frame_u16(p+1):0;
    if(mode==3 && (!group || group>0xfff7 || destination<0xfff8))return;
    if(mode==0 && destination!=0)return;
    const uint8_t *z=p+i+6;
    if((z[0]&0xef)!=1 || z[2]!=0x42)return;
    if(r->count && r->group!=group){r->ambiguous=true;r->group=0;}
    if(r->count && r->tsn==z[1])return;
    if(r->count<UINT16_MAX)r->count++;
    r->group=r->ambiguous?0:group;
    r->tsn=z[1];
    r->ctrl=z[3];
    r->ontime=lh_frame_u16(z+4);
}
