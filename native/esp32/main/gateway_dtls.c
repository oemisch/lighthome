// TRÅDFRI local CoAPS. No plaintext fallback, credential or packet logging.
#include "gateway_dtls.h"
#include "wifi.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mbedtls/ssl.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if !defined(MBEDTLS_SSL_PROTO_DTLS) || !defined(MBEDTLS_KEY_EXCHANGE_PSK_ENABLED) || !defined(MBEDTLS_CCM_C)
#error "Gateway needs mbedTLS DTLS 1.2 with PSK and AES-CCM"
#endif

struct lh_gateway_dtls {
    int fd;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config config;
    int64_t intermediate,final,deadline;
    bool poll_once;
};

static int random_bytes(void *ctx,unsigned char *out,size_t len) {
    (void)ctx;
    if(!lh_wifi_ready())return MBEDTLS_ERR_SSL_NO_RNG;
    esp_fill_random(out,len);
    return 0;
}

static void set_timer(void *ctx,uint32_t intermediate_ms,uint32_t final_ms) {
    lh_gateway_dtls_t *c=ctx;
    int64_t now=esp_timer_get_time();
    c->intermediate=now+1000LL*intermediate_ms;
    c->final=final_ms?now+1000LL*final_ms:0;
}

static int get_timer(void *ctx) {
    lh_gateway_dtls_t *c=ctx;
    if(!c->final)return -1;
    int64_t now=esp_timer_get_time();
    return now>=c->final?2:now>=c->intermediate?1:0;
}

static int send_udp(void *ctx,const unsigned char *buf,size_t len) {
    lh_gateway_dtls_t *c=ctx;
    if(esp_timer_get_time()>=c->deadline)return MBEDTLS_ERR_SSL_TIMEOUT;
    ssize_t n=send(c->fd,buf,len,MSG_DONTWAIT);
    if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR))
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    return n>=0 && (size_t)n==len?(int)n:MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int recv_udp(void *ctx,unsigned char *buf,size_t len) {
    lh_gateway_dtls_t *c=ctx;
    // A single library call can discard several unrelated records in a
    // row. Bound that path as well, including the zero-timeout poll.
    if(!c->poll_once && esp_timer_get_time()>=c->deadline)return MBEDTLS_ERR_SSL_WANT_READ;
    c->poll_once=false;
    ssize_t n=recv(c->fd,buf,len,MSG_DONTWAIT);
    if(n>0)return (int)n;
    if(n==0 || errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)
        return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

// Nonblocking BIO. Return to mbedTLS on each flight deadline so it can
// retransmit. Neither socket activity nor retransmission resets our budget.
static int wait_io(lh_gateway_dtls_t *c,int want) {
    if(want!=MBEDTLS_ERR_SSL_WANT_READ && want!=MBEDTLS_ERR_SSL_WANT_WRITE)return -1;
    bool reading=want==MBEDTLS_ERR_SSL_WANT_READ;
    int64_t now=esp_timer_get_time();
    if(now>=c->deadline)return reading?0:-1;
    int64_t until=c->deadline;
    if(reading && c->final && c->final<until)until=c->final;
    if(until<=now)return 1;
    int64_t delta=until-now;
    struct timeval tv={.tv_sec=delta/1000000,.tv_usec=delta%1000000};
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(c->fd,&fds);
    int rc=select(c->fd+1,reading?&fds:NULL,reading?NULL:&fds,NULL,&tv);
    if(rc<0 && errno!=EINTR)return -1;
    return esp_timer_get_time()<c->deadline?1:(reading?0:-1);
}

void lh_gateway_close(lh_gateway_dtls_t *c) {
    if(!c)return;
    if(c->fd>=0)close(c->fd);
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->config);
    lh_wipe(c,sizeof(*c));
    free(c);
}

lh_gateway_dtls_t *lh_gateway_open(const char *ipv4,const char *identity,const char *psk) {
    if(!ipv4 || !identity || !psk || !lh_wifi_ready())return NULL;
    size_t ilen=strnlen(identity,129),plen=strnlen(psk,MBEDTLS_PSK_MAX_LEN+1);
    if(!ilen || ilen>128 || !plen || plen>MBEDTLS_PSK_MAX_LEN)return NULL;
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_port=htons(5684)};
    if(inet_pton(AF_INET,ipv4,&addr.sin_addr)!=1)return NULL;
    uint32_t ip=ntohl(addr.sin_addr.s_addr);
    if((ip>>24)==0 || (ip>>24)==127 || (ip>>24)>=224)return NULL;

    lh_gateway_dtls_t *c=calloc(1,sizeof(*c));
    if(!c)return NULL;
    c->deadline=esp_timer_get_time()+12000000;
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->config);
    c->fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if(c->fd<0 || connect(c->fd,(const struct sockaddr *)&addr,sizeof(addr))!=0)goto fail;
    if(mbedtls_ssl_config_defaults(&c->config,MBEDTLS_SSL_IS_CLIENT,
            MBEDTLS_SSL_TRANSPORT_DATAGRAM,MBEDTLS_SSL_PRESET_DEFAULT)!=0)goto fail;
    mbedtls_ssl_conf_rng(&c->config,random_bytes,NULL);
    mbedtls_ssl_conf_handshake_timeout(&c->config,1000,8000);
    if(mbedtls_ssl_conf_psk(&c->config,(const unsigned char *)psk,plen,
                           (const unsigned char *)identity,ilen)!=0)goto fail;
    if(mbedtls_ssl_setup(&c->ssl,&c->config)!=0)goto fail;
    mbedtls_ssl_set_bio(&c->ssl,c,send_udp,recv_udp,NULL);
    mbedtls_ssl_set_timer_cb(&c->ssl,c,set_timer,get_timer);
    mbedtls_ssl_set_mtu(&c->ssl,1200);
    for(;;){
        int rc=mbedtls_ssl_handshake(&c->ssl);
        if(rc==0)return c;
        if(wait_io(c,rc)<=0)break;
    }
fail:
    lh_gateway_close(c);
    return NULL;
}

int lh_gateway_write(lh_gateway_dtls_t *c,const uint8_t *data,size_t len) {
    if(!c || !data || !len || len>MBEDTLS_SSL_OUT_CONTENT_LEN)return -1;
    c->poll_once=false;
    c->deadline=esp_timer_get_time()+1000000;
    for(;;){
        int rc=mbedtls_ssl_write(&c->ssl,data,len);
        if(rc>0)return (size_t)rc==len?rc:-1;
        if(wait_io(c,rc)<=0)return -1;
    }
}

int lh_gateway_read(lh_gateway_dtls_t *c,uint8_t *data,size_t cap,uint32_t timeout_ms) {
    if(!c || !data || !cap)return -1;
    c->poll_once=timeout_ms==0;
    c->deadline=esp_timer_get_time()+1000LL*timeout_ms;
    for(;;){
        int rc=mbedtls_ssl_read(&c->ssl,data,cap);
        // Reject truncation rather than parsing a partial CoAP response.
        if(rc>0)return mbedtls_ssl_get_bytes_avail(&c->ssl)==0?rc:-1;
        int ready=wait_io(c,rc);
        if(ready<=0)return ready;
    }
}
