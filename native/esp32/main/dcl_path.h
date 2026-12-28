#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
// Exact MainNet PKI lookup routes; no query or path traversal. Subject
// is an ASN.1 Name encoded in base64 and percent escaped by the caller.
static inline bool lh_dcl_hex(char c){return (c>='0'&&c<='9')||(c>='A'&&c<='F');}
static inline bool lh_dcl_skid(const char *s){
    size_t n=strlen(s);
    if(n!=40&&n!=59)return false;
    for(size_t i=0;i<n;i++){
        if(n==59&&i%3==2){if(s[i]!=':')return false;}
        else if(!lh_dcl_hex(s[i]))return false;
    }
    return true;
}
static inline bool lh_dcl_allowed_path(const char *path){
    const char cert[]="/dcl/pki/certificates/",rev[]="/dcl/pki/revocation-points/";
    if(!path)return false;
    size_t n=strnlen(path,2048);
    if(n==2048)return false;
    if(n>sizeof(rev)-1&&!strncmp(path,rev,sizeof(rev)-1))
        return lh_dcl_skid(path+sizeof(rev)-1);
    if(n<=sizeof(cert)-1||strncmp(path,cert,sizeof(cert)-1))return false;
    const char *subject=path+sizeof(cert)-1,*slash=strchr(subject,'/');
    if(!slash||slash==subject||!lh_dcl_skid(slash+1))return false;
    for(const char *p=subject;p<slash;p++){
        char c=*p;
        if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9'))continue;
        if(c!='%'||slash-p<3||
            !((p[1]=='2'&&p[2]=='B')||(p[1]=='2'&&p[2]=='F')||(p[1]=='3'&&p[2]=='D')))return false;
        p+=2;
    }
    return true;
}

// CRL URLs must come from an authenticated MainNet response and are never
// taken from the accessory. Additionally reject URL userinfo, fragments,
// single-label hosts, ports, IP literals, and control characters.
static inline bool lh_crl_url_allowed(const char *url){
    if(!url||strncmp(url,"https://",8)||strnlen(url,257)>256)return false;
    const char *host=url+8,*path=strchr(host,'/');
    if(!path||path==host||!path[1])return false;
    bool dot=false,alpha=false;
    for(const char *p=host;p<path;p++){
        char c=*p;
        if(c=='.'){if(p==host||p[-1]=='.')return false;dot=true;}
        else if((c>='a'&&c<='z')||(c>='A'&&c<='Z'))alpha=true;
        else if(!((c>='0'&&c<='9')||c=='-'))return false;
    }
    if(!dot||!alpha||path[-1]=='.')return false;
    for(const char *p=path;*p;p++)if((unsigned char)*p<=32||(unsigned char)*p>=127||*p=='#'||*p=='\\')return false;
    return true;
}
