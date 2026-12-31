// Exercise the actual POST handler after TLS authentication. No real sockets,
// credentials, radio calls, clock or persistent data are used by this test.
#include "../main/phone_power.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define LH_PHONE_HTTP_HOST_TEST
#define ESP_OK 0
typedef int esp_err_t;
typedef struct {
    int fd;
    const char *type;
    bool chunked;
    size_t content_len, received;
    int64_t delay;
    int recv_error;
    const char *status;
    bool json, no_store;
    char response[144];
} httpd_req_t;

static const char payload[]="desk/42/1";
static const char accepted[]="{\"accepted\":true,\"id\":\"desk\",\"revision\":\"42\",\"on\":true}";
static const char offline[]="{\"error\":\"controller_unavailable\"}";
static const char invalid[]="{\"error\":\"invalid_request\"}";
static const char forbidden[]="{\"error\":\"forbidden\"}";
static const uint8_t fingerprint[32]={1,2,3,[31]=4};
static const char *snapshot="{}";
static uint64_t snapshot_revision=42;
static bool accepting_requests=true, trusted=true, wifi=true, live=true;
static int64_t now;
static int calls;
static enum lh_power_result outcome;

static int httpd_req_to_sockfd(httpd_req_t *r) { return r->fd; }
static size_t httpd_req_get_hdr_value_len(httpd_req_t *r,const char *name)
{
    assert(!strcmp(name,"Transfer-Encoding"));
    return r->chunked ? strlen("chunked") : 0;
}
static esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r,const char *name,char *out,size_t cap)
{
    assert(!strcmp(name,"Content-Type"));
    if (!r->type || strlen(r->type)>=cap) return -1;
    strcpy(out,r->type);
    return ESP_OK;
}
static int httpd_req_recv(httpd_req_t *r,char *out,size_t size)
{
    assert(size==r->content_len-r->received && size>0);
    now+=r->delay;
    if (r->recv_error) return r->recv_error;
    if (r->received==sizeof(payload)-1) return 0;
    // Fragment every valid body across multiple reads.
    size_t n=size>3 ? 3 : size;
    assert(r->received+n<=sizeof(payload)-1);
    memcpy(out,payload+r->received,n);
    r->received+=n;
    return (int)n;
}
static void httpd_resp_set_hdr(httpd_req_t *r,const char *name,const char *value)
{
    assert(!strcmp(name,"Cache-Control") && !strcmp(value,"no-store"));
    r->no_store=true;
}
static void httpd_resp_set_type(httpd_req_t *r,const char *value)
{
    assert(!strcmp(value,"application/json"));
    r->json=true;
}
static void httpd_resp_set_status(httpd_req_t *r,const char *status) { r->status=status; }
static esp_err_t httpd_resp_sendstr(httpd_req_t *r,const char *body)
{
    assert(!r->response[0] && strlen(body)<sizeof r->response);
    strcpy(r->response,body);
    return ESP_OK;
}
static esp_err_t unavailable(httpd_req_t *r)
{
    httpd_resp_set_status(r,"503 Service Unavailable");
    return httpd_resp_sendstr(r,offline);
}
static int64_t esp_timer_get_time(void) { return now; }
static bool clock_valid(bool phone) { assert(phone); return trusted; }
static bool lh_wifi_ready(void) { return wifi; }
static bool lh_admin_live_revision(uint64_t revision) { return live && revision==42; }
enum lh_power_result lh_power_execute(uint64_t revision,const uint8_t peer[32],
    const char *body,size_t length,char receipt[144])
{
    assert(revision==42 && !memcmp(peer,fingerprint,32));
    assert(length==sizeof(payload)-1 && !memcmp(body,payload,length));
    calls++;
    strcpy(receipt,accepted);
    return outcome;
}

#include "../main/phone_power_http.inc"

static void expect(httpd_req_t r,const char *status,const char *response,int executions,size_t bytes)
{
    calls=0;
    assert(power_post(&r)==ESP_OK);
    assert(r.status && !strcmp(r.status,status) && !strcmp(r.response,response));
    assert(r.json && r.no_store && calls==executions && r.received==bytes);
}

int main(void)
{
    const size_t n=sizeof(payload)-1;
    const httpd_req_t request={.fd=7,.type="text/plain",.content_len=n};
    memcpy(power_peer,fingerprint,sizeof fingerprint);
    power_fd=request.fd;
    expect(request,"403 Forbidden",forbidden,0,0);
    persistent_listener=true;
    power_fd=-1;
    expect(request,"403 Forbidden",forbidden,0,0);
    power_fd=request.fd+1;
    expect(request,"403 Forbidden",forbidden,0,0);
    power_fd=request.fd;

    httpd_req_t bad=request;
    bad.type=NULL;
    expect(bad,"400 Bad Request",invalid,0,0);
    bad.type="application/json";
    expect(bad,"400 Bad Request",invalid,0,0);
    bad.type="text/html";
    expect(bad,"400 Bad Request",invalid,0,0);
    bad=request;
    bad.chunked=true;
    expect(bad,"400 Bad Request",invalid,0,0);
    bad=request;
    bad.content_len=4;
    expect(bad,"400 Bad Request",invalid,0,0);
    bad.content_len=64;
    expect(bad,"400 Bad Request",invalid,0,0);
    bad.content_len=n+1;
    expect(bad,"503 Service Unavailable",offline,0,n);
    bad=request;
    bad.recv_error=-1;
    expect(bad,"503 Service Unavailable",offline,0,0);
    bad=request;
    bad.delay=1000000;
    expect(bad,"503 Service Unavailable",offline,0,6);

    trusted=false;
    expect(request,"503 Service Unavailable",offline,0,n);
    trusted=true;
    wifi=false;
    expect(request,"503 Service Unavailable",offline,0,n);
    wifi=true;
    live=false;
    expect(request,"503 Service Unavailable",offline,0,n);
    live=true;
    accepting_requests=false;
    expect(request,"503 Service Unavailable",offline,0,n);
    accepting_requests=true;
    snapshot=NULL;
    expect(request,"503 Service Unavailable",offline,0,n);
    snapshot="{}";

    outcome=LH_POWER_INVALID;
    expect(request,"400 Bad Request",invalid,1,n);
    outcome=LH_POWER_DENIED;
    expect(request,"409 Conflict","{\"error\":\"scope_changed\"}",1,n);
    outcome=LH_POWER_UNAVAILABLE;
    expect(request,"503 Service Unavailable",offline,1,n);
    outcome=LH_POWER_ACCEPTED;
    expect(request,"202 Accepted",accepted,1,n);
    puts("Phone POST handler checks passed");
}
