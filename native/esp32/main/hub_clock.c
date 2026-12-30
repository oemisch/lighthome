#include "hub_clock.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include "mbedtls/ssl.h"
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#include "esp_random.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#else
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <sys/time.h>
#endif

static int64_t microseconds(void)
{
#ifdef ESP_PLATFORM
    return esp_timer_get_time();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#endif
}

static int entropy(void *unused, unsigned char *buf, size_t length)
{
    (void)unused;
#ifdef ESP_PLATFORM
    esp_fill_random(buf, length);
#else
    arc4random_buf(buf, length);
#endif
    return 0;
}

typedef struct {
    int fd;
    int64_t deadline;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config config;
} clock_session_t;

static int transmit(void *arg, const unsigned char *data, size_t n)
{
    clock_session_t *s = arg;
    return microseconds() < s->deadline ? (int)send(s->fd, data, n, 0) : MBEDTLS_ERR_SSL_TIMEOUT;
}

static int receive(void *arg, unsigned char *data, size_t n)
{
    clock_session_t *s = arg;
    return microseconds() < s->deadline ? (int)recv(s->fd, data, n, 0) : MBEDTLS_ERR_SSL_TIMEOUT;
}

static bool dial(int fd, const struct sockaddr_in *address)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (fd >= FD_SETSIZE || flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK)) return false;
    if (connect(fd, (const struct sockaddr *)address, sizeof *address)) {
        if (errno != EINPROGRESS) return false;
        fd_set sockets;
        FD_ZERO(&sockets);
        FD_SET(fd, &sockets);
        struct timeval wait = {.tv_sec=2};
        int error = 0;
        socklen_t len = sizeof error;
        if (select(fd+1, NULL, &sockets, NULL, &wait) != 1 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error) return false;
    }
    struct timeval limit = {.tv_sec=2};
    return !fcntl(fd, F_SETFL, flags) &&
           !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit) &&
           !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
}

bool lh_clock_read(const lh_clock_source_t *source, uint64_t floor, uint64_t *utc)
{
    static const unsigned char identity[] = "lh-lab-time-v1";
    static const int suites[] = {MBEDTLS_TLS_PSK_WITH_AES_128_GCM_SHA256, 0};
    static const uint8_t empty[32] = {0};
    if (!source || !utc || !source->port || !memchr(source->ipv4, 0, sizeof source->ipv4) ||
        !memcmp(source->key, empty, sizeof empty)) return false;
    struct sockaddr_in addr = {.sin_family=AF_INET, .sin_port=htons(source->port)};
    if (inet_pton(AF_INET, source->ipv4, &addr.sin_addr) != 1) return false;
    clock_session_t *s = calloc(1, sizeof *s);
    if (!s) return false;
    s->deadline = microseconds() + 5000000;
    s->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    mbedtls_ssl_init(&s->ssl);
    mbedtls_ssl_config_init(&s->config);
    bool ok = false;
    if (s->fd < 0 || !dial(s->fd, &addr) ||
        mbedtls_ssl_config_defaults(&s->config, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) goto done;
    mbedtls_ssl_conf_rng(&s->config, entropy, NULL);
    mbedtls_ssl_conf_ciphersuites(&s->config, suites);
    mbedtls_ssl_conf_min_tls_version(&s->config, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&s->config, MBEDTLS_SSL_VERSION_TLS1_2);
    if (mbedtls_ssl_conf_psk(&s->config, source->key, sizeof source->key, identity, sizeof identity-1) ||
        mbedtls_ssl_setup(&s->ssl, &s->config)) goto done;
    mbedtls_ssl_set_bio(&s->ssl, s, transmit, receive, NULL);
    if (mbedtls_ssl_handshake(&s->ssl)) goto done;
    // One big-endian Unix timestamp from a fresh authenticated session.
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        uint8_t byte;
        if (mbedtls_ssl_read(&s->ssl, &byte, 1) != 1) goto done;
        value = (value << 8) | byte;
    }
    if (microseconds() >= s->deadline || value < 1704067200ULL ||
        value >= 4102444800ULL || value < floor) goto done;
    *utc = value;
    ok = true;
done:
    if (s->fd >= 0) close(s->fd);
    mbedtls_ssl_free(&s->ssl);
    mbedtls_ssl_config_free(&s->config);
    free(s);
    return ok;
}

bool lh_clock_current(uint64_t sample, int64_t since_us, uint64_t wall)
{
    if (!sample || since_us < 0 || since_us >= 1200000000LL) return false;
    uint64_t expected = sample + (uint64_t)(since_us / 1000000);
    return wall >= expected - 2 && wall <= expected + 2;
}
