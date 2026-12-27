#define _POSIX_C_SOURCE 200809L
#include <coap3/coap.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct tradfri_coap {
    coap_context_t *context;
    coap_session_t *session;
    coap_dtls_cpsk_t psk;
    uint8_t token[8];
    size_t token_length;
    uint8_t *reply;
    size_t reply_size;
    size_t received;
    int result;
};

void tradfri_coap_init(void) {
    coap_startup();
}

static coap_response_t receive(coap_session_t *session, const coap_pdu_t *sent,
                               const coap_pdu_t *response, coap_mid_t mid) {
    (void)sent;
    (void)mid;
    struct tradfri_coap *client = coap_session_get_app_data(session);
    coap_bin_const_t token = coap_pdu_get_token(response);
    if (!client->reply || token.length != client->token_length ||
        memcmp(token.s, client->token, token.length) != 0)
        return COAP_RESPONSE_FAIL;

    const uint8_t *data = NULL;
    size_t length = 0, offset = 0, total = 0;
    if (coap_get_data_large(response, &length, &data, &offset, &total)) {
        if (offset != 0 || total != length || length > client->reply_size) {
            client->result = -2;
            return COAP_RESPONSE_OK;
        }
        memcpy(client->reply, data, length);
    }
    client->received = length;
    client->result = coap_pdu_get_code(response);
    return COAP_RESPONSE_OK;
}

void tradfri_coap_close(struct tradfri_coap *client) {
    if (client->session)
        coap_session_release(client->session);
    if (client->context)
        coap_free_context(client->context);
    free(client);
}

struct tradfri_coap *tradfri_coap_open(const uint8_t host[4], uint16_t port,
                                       const uint8_t *identity, size_t identity_length,
                                       const uint8_t *key, size_t key_length) {
    if (!coap_dtls_is_supported())
        return NULL;
    struct tradfri_coap *client = calloc(1, sizeof(*client));
    if (!client)
        return NULL;
    client->context = coap_new_context(NULL);
    if (!client->context)
        goto fail;

    coap_context_set_block_mode(client->context, COAP_BLOCK_USE_LIBCOAP | COAP_BLOCK_SINGLE_BODY);
    coap_register_response_handler(client->context, receive);
    coap_address_t peer;
    coap_address_init(&peer);
    peer.addr.sin.sin_family = AF_INET;
    peer.addr.sin.sin_port = htons(port);
    memcpy(&peer.addr.sin.sin_addr.s_addr, host, 4);
    peer.size = sizeof(peer.addr.sin);

    client->psk.version = COAP_DTLS_CPSK_SETUP_VERSION;
    client->psk.psk_info.identity = (coap_bin_const_t){identity_length, identity};
    client->psk.psk_info.key = (coap_bin_const_t){key_length, key};
    client->session = coap_new_client_session_psk2(
        client->context, NULL, &peer, COAP_PROTO_DTLS, &client->psk);
    if (!client->session)
        goto fail;
    coap_session_set_app_data(client->session, client);
    return client;
fail:
    tradfri_coap_close(client);
    return NULL;
}

static int64_t monotonic_ms(void) {
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0)
        return -1;
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

int tradfri_coap_request(struct tradfri_coap *client, const char *id,
                         const uint8_t *payload, size_t payload_size,
                         uint8_t *reply, size_t *reply_size,
                         uint32_t timeout_ms) {
    int64_t start = monotonic_ms();
    if (start < 0)
        return -1;
    coap_pdu_t *request = coap_new_pdu(
        COAP_MESSAGE_CON, payload_size ? COAP_REQUEST_CODE_PUT : COAP_REQUEST_CODE_GET,
        client->session);
    if (!request)
        return -1;

    coap_session_new_token(client->session, &client->token_length, client->token);
    if (!coap_add_token(request, client->token_length, client->token) ||
        !coap_add_option(request, COAP_OPTION_URI_PATH, 5, (const uint8_t *)"15001") ||
        (id && !coap_add_option(request, COAP_OPTION_URI_PATH, strlen(id), (const uint8_t *)id)) ||
        (payload_size && (!coap_add_option(request, COAP_OPTION_CONTENT_FORMAT, 1,
                                           (const uint8_t[]){COAP_MEDIATYPE_APPLICATION_JSON}) ||
                          !coap_add_data(request, payload_size, payload)))) {
        coap_delete_pdu(request);
        return -1;
    }

    client->reply = reply;
    client->reply_size = *reply_size;
    client->received = 0;
    client->result = 0;
    if (coap_send(client->session, request) == COAP_INVALID_MID) {
        client->result = -1;
    } else {
        while (!client->result) {
            int64_t now = monotonic_ms();
            if (now < 0 || now - start >= timeout_ms) {
                client->result = -1;
                break;
            }
            if (coap_io_process(client->context, timeout_ms - (uint32_t)(now - start)) < 0)
                client->result = -1;
        }
    }
    client->reply = NULL;
    *reply_size = client->received;
    return client->result;
}
