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
    uint16_t group,cluster,profile;
    uint8_t aps,len,source,flags,command,destination;
} lh_motion_header_t;

// Keep only protocol metadata, never raw payloads or device addresses.
// Prefer On/Off over unrelated traffic in the same polling interval.
static inline void lh_motion_header(lh_motion_header_t *r,const uint8_t *p,size_t n,uint16_t dst){
    if(!n || n>127)return;
    lh_motion_header_t h={.aps=p[0],.len=n,.destination=dst==0?0:dst>=0xfff8?2:1};
    unsigned mode=(p[0]>>2)&3;
    unsigned i=mode==3?3:2;
    if((p[0]&3)==0 && mode!=1 && n>=i+6){
        h.group=mode==3?lh_frame_u16(p+1):0;
        h.cluster=lh_frame_u16(p+i);
        h.profile=lh_frame_u16(p+i+2);
        h.source=p[i+4];
        if(!(p[0]&0xa0) && h.profile && n>=i+9){
            h.flags=p[i+6];
            unsigned cmd=i+8+((h.flags&4)?2:0);
            if(cmd<n)h.command=p[cmd];
        }
    }
    if(r->cluster!=6 || h.cluster==6)*r=h;
}

typedef struct {
    uint16_t count,group,ontime;
    uint8_t ctrl,tsn;
    bool ambiguous,grouped;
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
    if(mode==3 && (group>0xfff7 || destination<0xfff8))return;
    if(mode==0 && destination!=0)return;
    const uint8_t *z=p+i+6;
    if((z[0]&0xef)!=1 || z[2]!=0x42)return;
    if(r->count && (r->group!=group || r->grouped!=(mode==3))){r->ambiguous=true;r->group=0;}
    if(r->count && r->tsn==z[1])return;
    if(r->count<UINT16_MAX)r->count++;
    r->group=r->ambiguous?0:group;
    r->grouped=mode==3;
    r->tsn=z[1];
    r->ctrl=z[3];
    r->ontime=lh_frame_u16(z+4);
}

// A group-zero event must be forwarded by the selected router, with a
// counter newer than a verified lamp baseline on this boot. The register
// is per transmitting hop and shared with its ordinary read responses.
typedef struct {
    uint32_t highest;
    uint8_t sequence;
    bool anchored;
} lh_motion_counter_t;

static inline bool lh_motion_forward(lh_motion_counter_t *c,uint32_t frame,uint8_t sequence,bool control){
    if(!c->anchored){
        if(control)*c=(lh_motion_counter_t){frame,sequence,true};
        return false;
    }
    if(sequence!=c->sequence || frame<=c->highest)return false;
    c->highest=frame;
    return !control;
}
