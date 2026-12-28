#include "matter.h"
#include "wifi.h"
#include "config.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdatomic.h>
#include "esp_console.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

uint64_t lh_matter_now(void) { return esp_timer_get_time(); }
void lh_matter_delay(void) { vTaskDelay(1); }
void lh_matter_random(uint8_t *buf, size_t len) { esp_fill_random(buf, len); }
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
void lh_matter_enter(void) { portENTER_CRITICAL(&mux); }
void lh_matter_exit(void) { portEXIT_CRITICAL(&mux); }

// Return 0 for would-block, negative for permanent failure. Nonblocking calls
// are cancel-safe: no datagram is consumed until recvfrom actually succeeds.
int lh_udp_ready(int fd) {
    fd_set readfds;
    FD_ZERO(&readfds); FD_SET(fd, &readfds);
    struct timeval zero = {0};
    int r = select(fd+1, &readfds, NULL, NULL, &zero);
    return r < 0 && errno == EINTR ? 0 : r;
}
int lh_udp_recv(int fd, uint8_t *buf, size_t cap, uint8_t *addr, uint16_t *port, uint32_t *scope) {
    struct sockaddr_in6 sender = {0};
    struct iovec iov = {.iov_base=buf, .iov_len=cap};
    struct msghdr msg = {.msg_name=&sender, .msg_namelen=sizeof(sender), .msg_iov=&iov, .msg_iovlen=1};
    // MSG_TRUNC: discard oversized datagrams rather than parse truncated packets.
    int n = recvmsg(fd, &msg, MSG_DONTWAIT);
    if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
    if (!n || n > cap || (msg.msg_flags & MSG_TRUNC) || sender.sin6_family != AF_INET6) return 0;
    memcpy(addr, &sender.sin6_addr, 16);
    *port = ntohs(sender.sin6_port); *scope = sender.sin6_scope_id;
    return n;
}
int lh_udp_send(int fd, const uint8_t *buf, size_t len, const uint8_t *addr, uint16_t port, uint32_t scope) {
    struct sockaddr_in6 dest = {.sin6_family = AF_INET6, .sin6_port = htons(port), .sin6_scope_id = scope};
    memcpy(&dest.sin6_addr, addr, 16);
    int n = sendto(fd, buf, len, MSG_DONTWAIT, (struct sockaddr *)&dest, sizeof(dest));
    if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
    return n == len ? 1 : -1;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c-'0';
    if (c >= 'a' && c <= 'f') return c-'a'+10;
    if (c >= 'A' && c <= 'F') return c-'A'+10;
    return -1;
}
static int prompt_hex(const char *prompt, uint8_t *out, size_t max, size_t min) {
    char *text = calloc(1, max*2+1);
    if (!text) return -1;
    int result = -1;
    if (!lh_hidden_input(prompt, text, max*2+1)) goto done;
    size_t n = strlen(text);
    if (n%2 || n/2 < min || n/2 > max) goto done;
    for (size_t i=0; i<n/2; i++) {
        int a=hex_digit(text[i*2]), b=hex_digit(text[i*2+1]);
        if (a<0 || b<0) goto done;
        out[i]=(a<<4)|b;
    }
    result=n/2;
done:
    lh_wipe(text, max*2+1); free(text);
    return result;
}

bool lh_matter_prompt_identity(lh_matter_request_t *r) {
    int n;
    puts("Use ONLY a separately commissioned lab fabric. Never import the running Pi's identity.");
    if (prompt_hex("Lab controller private key (hex)",r->key,32,32)<0 ||
        prompt_hex("Lab fabric IPK (hex)",r->ipk,16,16)<0) return false;
    if ((n=prompt_hex("Lab RCAC (Matter TLV hex)",r->root,LH_CERT_MAX,1))<0) return false;
    r->root_len=n;
    if ((n=prompt_hex("Lab controller NOC (Matter TLV hex)",r->noc,LH_CERT_MAX,1))<0) return false;
    r->noc_len=n;
    if ((n=prompt_hex("Lab ICAC (Matter TLV hex or empty)",r->icac,LH_CERT_MAX,0))<0) return false;
    r->icac_len=n;
    return true;
}

static bool decimal(const char *s, uint64_t max, uint64_t *out) {
    if (!*s) return false;
    for (const char *p=s; *p; ++p) if (*p<'0' || *p>'9') return false;
    errno=0; char *end;
    unsigned long long val=strtoull(s,&end,10);
    if (errno || *end || !val || val>max) return false;
    *out=val; return true;
}

static atomic_bool routing, stop_requested;
static atomic_int route_result;
bool lh_matter_route_busy(void) { return atomic_load(&routing); }
bool lh_matter_route_continue(void) { return !atomic_load(&stop_requested) && lh_wifi_ready(); }
bool lh_matter_route_stopping(void) { return atomic_load(&stop_requested); }
void lh_matter_route_ready(void) { puts("Matter route ready"); }

static atomic_uint ready_lamps, ready_wheels, managed_stack_remaining;
static int64_t last_stack_measure;
static atomic_bool mdns_joined;
static atomic_int mdns_error;
void lh_matter_managed_health(uint16_t lamps,uint8_t wheels) {
    atomic_store(&ready_lamps,lamps);atomic_store(&ready_wheels,wheels);
    int64_t now=esp_timer_get_time();
    if (!last_stack_measure || now-last_stack_measure>=5000000LL) {
        last_stack_measure=now;
        atomic_store(&managed_stack_remaining,uxTaskGetStackHighWaterMark(NULL));
    }
}
void lh_matter_managed_started(uint8_t lamps,uint8_t wheels) {
    last_stack_measure=0;
    atomic_store(&managed_stack_remaining,0);
    printf("Matter controller started lamps=%u wheels=%u (connecting)\n",lamps,wheels);
}
static int open_udp(void) {
    int fd=socket(AF_INET6,SOCK_DGRAM,IPPROTO_UDP);
    if (fd<0) return -1;
    struct sockaddr_in6 addr={.sin6_family=AF_INET6};
    if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))<0) {close(fd);return -1;}
    return fd;
}
// Use a single IPv6 mDNS multicast socket on the station interface; the
// rs-matter built-in resolver owns DNS parsing, matching, retries and ranking.
int lh_mdns_open(unsigned scope) {
    atomic_store(&mdns_joined,false);
    if (!scope||scope>255){atomic_store(&mdns_error,EINVAL);return -1;}
    int fd=socket(AF_INET6,SOCK_DGRAM,IPPROTO_UDP);
    if(fd<0){atomic_store(&mdns_error,errno);return -1;}
    int yes=1;uint8_t hops=255,interface=(uint8_t)scope;
    struct sockaddr_in6 addr={.sin6_family=AF_INET6,.sin6_port=htons(5353)};
    struct ipv6_mreq group={.ipv6mr_interface=scope};
    if(inet_pton(AF_INET6,"ff02::fb",&group.ipv6mr_multiaddr)!=1 ||
       setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes))<0 ||
       setsockopt(fd,IPPROTO_IPV6,IPV6_V6ONLY,&yes,sizeof(yes))<0 ||
       bind(fd,(struct sockaddr*)&addr,sizeof(addr))<0 ||
       setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_IF,&interface,sizeof(interface))<0 ||
       setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_HOPS,&hops,sizeof(hops))<0 ||
       setsockopt(fd,IPPROTO_IPV6,IPV6_JOIN_GROUP,&group,sizeof(group))<0){atomic_store(&mdns_error,errno);close(fd);return -1;}
    atomic_store(&mdns_error,0);atomic_store(&mdns_joined,true);
    return fd;
}
void lh_mdns_close(int fd){atomic_store(&mdns_joined,false);if(fd>=0)close(fd);}

extern bool lh_matter_validate_identity_impl(const lh_matter_request_t *r);
typedef struct {const lh_matter_request_t *request;SemaphoreHandle_t done;bool valid;} validation_t;
static void validate_task(void *ptr){
    validation_t *v=ptr;v->valid=lh_matter_validate_identity_impl(v->request);
    xSemaphoreGive(v->done);vTaskDelete(NULL);
}
bool lh_matter_validate_identity(const lh_matter_request_t *r) {
    validation_t v={.request=r,.done=xSemaphoreCreateBinary()};
    if(!v.done)return false;
    bool started=xTaskCreate(validate_task,"fabric-check",64*1024,&v,5,NULL)==pdPASS;
    if(started)xSemaphoreTake(v.done,portMAX_DELAY);
    vSemaphoreDelete(v.done);
    return started&&v.valid;
}
typedef struct {
    lh_matter_request_t request;
    SemaphoreHandle_t done;
    int result, fd;
} job_t;
static void run_task(void *arg) {
    job_t *job=arg;
    if (job->request.action==9 && job->fd<0) {
        job->result=-10; // enter the same retry path even if the AP is down
    } else job->result=lh_matter_run(&job->request,job->fd);
    if (job->request.action==9) {
        unsigned delay=1;
        while (job->result==-10 && !atomic_load(&stop_requested)) {
            lh_matter_managed_health(0,0);
            if (job->fd>=0) close(job->fd);
            job->fd=-1;
            bool was_ready=lh_wifi_ready();
            if (!was_ready) lh_wifi_reconnect();
            for (unsigned i=0;i<delay && !atomic_load(&stop_requested);i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (!was_ready && lh_wifi_ready()) break;
            }
            if (atomic_load(&stop_requested)) {job->result=4;break;}
            if (delay<30) delay=delay>15?30:delay*2;
            if (!lh_wifi_ready()) continue;
            job->fd=open_udp();
            if (job->fd<0) continue;
            job->request.scope=lh_wifi_scope();
            int64_t began=esp_timer_get_time();
            job->result=lh_matter_run(&job->request,job->fd);
            if (esp_timer_get_time()-began>30000000LL) delay=1;
        }
        if (atomic_load(&stop_requested)) job->result=4;
    }
    printf("Matter task stack remaining=%u bytes\n", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if (job->request.action>=8) {
        int result=job->result;
        if (job->fd>=0) close(job->fd);
        lh_wipe(job,sizeof(*job)); free(job);
        lh_matter_managed_health(0,0);
        atomic_store(&route_result,result);
        if (result==4) puts("Matter route stopped");
        else printf("Matter route failed (stage %d)\n",result);
        atomic_store(&routing,false);
    } else xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

bool lh_matter_start_saved(const lh_matter_request_t *request) {
    if (!request || request->action!=9 || atomic_exchange(&routing,true)) return false;
    job_t *job=calloc(1,sizeof(*job));
    if (!job) {atomic_store(&routing,false);return false;}
    job->request=*request;job->fd=-1;
    atomic_store(&stop_requested,false);atomic_store(&route_result,0);
    if (xTaskCreate(run_task,"matter-route",64*1024,job,5,NULL)!=pdPASS) {
        lh_wipe(job,sizeof(*job));free(job);atomic_store(&routing,false);return false;
    }
    return true;
}

static int run(int argc, char **argv) {
    bool managed=argc>0 && !strcmp(argv[0],"matter-run");
    if ((managed && argc!=4) || (!managed && argc != 8 && argc != 14) || !lh_wifi_ready() || lh_matter_route_busy()) {
        if (managed) puts("Usage: matter-run REVISION LOCAL_NODE VENDOR_ID (Wi-Fi ready, controller stopped)");
        else puts("Usage: matter-power IPv6 PORT PEER_NODE ENDPOINT read|on|off|watch|white|up|down|toggle|route LOCAL_NODE VENDOR_ID [TARGET_IPV6 PORT NODE ENDPOINT POSITION white|level|outlet]");
        return 1;
    }
    job_t *job=calloc(1,sizeof(*job));
    if (!job) return 1;
    lh_matter_request_t *r=&job->request;
    uint64_t number;
    int result=1;
    job->fd=-1;
    if (managed) {
        if (!decimal(argv[1],UINT64_MAX,&r->target_node) ||
            !decimal(argv[2],0xffffffefffffffffULL,&r->local_node) ||
            !decimal(argv[3],65535,&number)) goto done;
        r->vendor=number;r->action=9;
        uint64_t revision=0;
        uint8_t *data=malloc(LH_CONFIG_MAX);
        if (!data) goto done;
        int len=lh_config_load(data,LH_CONFIG_MAX,&revision);
        free(data);
        if (len<=0 || revision!=r->target_node) {puts("Configuration revision mismatch.");goto done;}
    } else {
    if (inet_pton(AF_INET6,argv[1],r->address)!=1 || r->address[0]==0xff ||
        !decimal(argv[2],65535,&number)) goto done;
    r->port=number;
    if (!decimal(argv[3],0xffffffefffffffffULL,&r->peer_node) ||
        (!decimal(argv[4],65535,&number) && strcmp(argv[4],"0"))) goto done;
    if (!strcmp(argv[4],"0")) number=0;
    r->endpoint=number;
    if (!strcmp(argv[5],"read")) r->action=0;
    else if (!strcmp(argv[5],"off")) r->action=1;
    else if (!strcmp(argv[5],"on")) r->action=2;
    else if (!strcmp(argv[5],"watch")) r->action=3;
    else if (!strcmp(argv[5],"white")) r->action=4;
    else if (!strcmp(argv[5],"up")) r->action=5;
    else if (!strcmp(argv[5],"down")) r->action=6;
    else if (!strcmp(argv[5],"toggle")) r->action=7;
    else if (!strcmp(argv[5],"route")) r->action=8;
    else goto done;
    if (!decimal(argv[6],0xffffffefffffffffULL,&r->local_node) ||
        r->local_node==r->peer_node || !decimal(argv[7],65535,&number)) goto done;
    r->vendor=number;
    if (r->action==8) {
        // The endpoint argument is a Zigbee position bitmask (0..7).
        if (r->endpoint>7 || (!r->endpoint && argc!=14)) goto done;
        if (argc==14) {
            if (inet_pton(AF_INET6,argv[8],r->target_address)!=1 ||
                r->target_address[0]==0xff || !decimal(argv[9],65535,&number)) goto done;
            r->target_port=number;
            if (!decimal(argv[10],0xffffffefffffffffULL,&r->target_node) ||
                r->target_node==r->local_node || r->target_node==r->peer_node ||
                !decimal(argv[11],65535,&number)) goto done;
            r->target_endpoint=number;
            if (!decimal(argv[12],3,&number) || (r->endpoint & (1u<<(number-1)))) goto done;
            r->target_position=number;
            if (!strcmp(argv[13],"white")) r->target_profile=1;
            else if (!strcmp(argv[13],"level")) r->target_profile=2;
            else if (!strcmp(argv[13],"outlet")) r->target_profile=3;
            else goto done;
        }
    } else if (argc!=8 || !r->endpoint) goto done;
    }
    r->scope=lh_wifi_scope();
    if (!lh_matter_prompt_identity(r)) goto done;
    if (!lh_wifi_ready()) goto done;
    job->fd=open_udp();
    if (job->fd<0) goto done;
    if (r->action>=8) {
        atomic_store(&stop_requested,false);
        atomic_store(&route_result,0);
        atomic_store(&routing,true);
        if (xTaskCreate(run_task,"matter-route",64*1024,job,5,NULL)!=pdPASS) {
            atomic_store(&routing,false);
            puts("Could not allocate Matter route task."); goto done;
        }
        // Task owns the credentials, socket and job until stop or failure.
        return 0;
    }
    job->done=xSemaphoreCreateBinary();
    if (!job->done || xTaskCreate(run_task,"matter-bench",64*1024,job,5,NULL)!=pdPASS) {
        puts("Could not allocate Matter task."); goto done;
    }
    xSemaphoreTake(job->done,portMAX_DELAY);
    result=job->result;
    if (result==3) { puts("Matter white test completed"); result=0; }
    else if (result==2) { puts("Matter wheel watch completed"); result=0; }
    else if (result==0 || result==1) { printf("Matter OnOff readback=%d\n",result); result=0; }
    else { printf("Matter request failed (stage %d)\n",result); result=1; }
done:
    if (job->fd>=0) close(job->fd);
    if (job->done) vSemaphoreDelete(job->done);
    lh_wipe(job,sizeof(*job)); free(job);
    return result;
}
void lh_matter_watch_ready(uint16_t interval) { printf("Matter wheel subscribed (max interval=%u); turn/press for 60 seconds.\n",interval); }
void lh_matter_wheel_event(uint16_t endpoint, uint8_t kind, uint8_t count) { printf("Matter wheel endpoint=%u kind=%u count=%u\n",endpoint,kind,count); }
void lh_matter_white_report(bool on, uint8_t level, uint16_t mired, uint16_t min, uint16_t max) { printf("Matter white on=%d level=%u mired=%u range=%u-%u\n",on,level,mired,min,max); }
static int net_test(int argc, char **argv) {
    (void)argv;
    if (argc != 1 || !lh_wifi_ready() || lh_matter_route_busy()) return 1;
    struct sockaddr_in6 addr={.sin6_family=AF_INET6,.sin6_addr=IN6ADDR_LOOPBACK_INIT};
    socklen_t len=sizeof(addr);
    int fd=socket(AF_INET6,SOCK_DGRAM,IPPROTO_UDP);
    if (fd<0) return 1;
    int result=1;
    if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))==0 &&
        getsockname(fd,(struct sockaddr *)&addr,&len)==0) {
        result=lh_matter_net_test(fd,ntohs(addr.sin6_port));
    }
    close(fd);
    printf("Matter UDP/timer loopback=%s\n",result?"failed":"passed");
    return result;
}
static int route_stop(int argc,char **argv) {
    (void)argv;
    if (argc!=1 || !lh_matter_route_busy()) return 1;
    atomic_store(&stop_requested,true);
    puts("Matter route stop requested; wait for stopped status.");
    return 0;
}
static int route_status(int argc,char **argv) {
    (void)argv;
    if (argc!=1) return 1;
    printf("Matter route running=%d stop_requested=%d result=%d\n",
           lh_matter_route_busy(),atomic_load(&stop_requested),atomic_load(&route_result));
    printf("Managed fresh lamp mask=0x%04x subscribed wheel mask=0x%02x\n",
           atomic_load(&ready_lamps),atomic_load(&ready_wheels));
    printf("mDNS socket_joined=%d last_error=%d managed_stack_remaining=%u\n",atomic_load(&mdns_joined),atomic_load(&mdns_error),atomic_load(&managed_stack_remaining));
    return 0;
}
void lh_matter_register_console(void) {
    const esp_console_cmd_t cmd={.command="matter-power",.help="Lab fabric CASE power, wheel watch, or automatic route; hidden prompts",.func=run};
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
    const esp_console_cmd_t managed={.command="matter-run",.help="Run saved topology: REVISION LOCAL_NODE VENDOR_ID (lab fabric hidden prompts)",.func=run};
    ESP_ERROR_CHECK(esp_console_cmd_register(&managed));
    const esp_console_cmd_t test={.command="matter-net-test",.help="Test embedded UDP and timer over IPv6 loopback",.func=net_test};
    ESP_ERROR_CHECK(esp_console_cmd_register(&test));
    const esp_console_cmd_t stop={.command="matter-stop",.help="Stop automatic Matter routing",.func=route_stop};
    const esp_console_cmd_t status={.command="matter-status",.help="Inspect Matter route task",.func=route_status};
    ESP_ERROR_CHECK(esp_console_cmd_register(&stop));
    ESP_ERROR_CHECK(esp_console_cmd_register(&status));
}
