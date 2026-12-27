#define _POSIX_C_SOURCE 200809L
#include <coap3/coap.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct tradfri_request {
    struct tradfri_request *next;
    uint8_t token[8];
    size_t token_length;
    uint8_t *reply;
    size_t reply_size;
    size_t received;
    int64_t deadline;
    int result;
};

struct tradfri_coap {
    coap_context_t *context;
    coap_session_t *session;
    coap_dtls_cpsk_t psk;
    struct tradfri_request *requests;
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
    struct tradfri_request *request = client->requests;
    for (; request; request = request->next) {
        if (token.length == request->token_length &&
            memcmp(token.s, request->token, token.length) == 0)
            break;
    }
    if (!request || request->result)
        return COAP_RESPONSE_FAIL;

    const uint8_t *data = NULL;
    size_t length = 0, offset = 0, total = 0;
    if (coap_get_data_large(response, &length, &data, &offset, &total)) {
        if (offset != 0 || total != length || length > request->reply_size) {
            request->result = -2;
            return COAP_RESPONSE_OK;
        }
        memcpy(request->reply, data, length);
    }
    request->received = length;
    request->result = coap_pdu_get_code(response);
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

static void unlink_request(struct tradfri_coap *client, struct tradfri_request *request) {
    struct tradfri_request **link = &client->requests;
    for (; *link && *link != request; link = &(*link)->next) {}
    if (*link)
        *link = request->next;
}

static int start_request(struct tradfri_coap *client, struct tradfri_request *request,
                         const char *id, const uint8_t *payload, size_t payload_size,
                         uint8_t *reply, size_t reply_size, uint32_t timeout_ms) {
    int64_t start = monotonic_ms();
    if (start < 0)
        return 0;
    coap_pdu_t *pdu = coap_new_pdu(
        COAP_MESSAGE_CON, payload_size ? COAP_REQUEST_CODE_PUT : COAP_REQUEST_CODE_GET,
        client->session);
    if (!pdu)
        return 0;

    coap_session_new_token(client->session, &request->token_length, request->token);
    if (!coap_add_token(pdu, request->token_length, request->token) ||
        !coap_add_option(pdu, COAP_OPTION_URI_PATH, 5, (const uint8_t *)"15001") ||
        (id && !coap_add_option(pdu, COAP_OPTION_URI_PATH, strlen(id), (const uint8_t *)id)) ||
        (payload_size && (!coap_add_option(pdu, COAP_OPTION_CONTENT_FORMAT, 1,
                                           (const uint8_t[]){COAP_MEDIATYPE_APPLICATION_JSON}) ||
                          !coap_add_data(pdu, payload_size, payload)))) {
        coap_delete_pdu(pdu);
        return 0;
    }

    request->reply = reply;
    request->reply_size = reply_size;
    request->deadline = start + timeout_ms;
    request->next = client->requests;
    client->requests = request;
    if (coap_send(client->session, pdu) == COAP_INVALID_MID) {
        unlink_request(client, request);
        return 0;
    }
    return 1;
}

// A pending asynchronous request owns its list entry. Its caller owns the
// reply buffer and keeps it alive until tradfri_coap_finish().
struct tradfri_request *tradfri_coap_start(struct tradfri_coap *client,
                                          const char *id, const uint8_t *payload,
                                          size_t payload_size, uint8_t *reply,
                                          size_t reply_size, uint32_t timeout_ms) {
    struct tradfri_request *request = calloc(1, sizeof(*request));
    if (request && !start_request(client, request, id, payload, payload_size,
                                  reply, reply_size, timeout_ms)) {
        free(request);
        return NULL;
    }
    return request;
}

int tradfri_coap_process(struct tradfri_coap *client) {
    return coap_io_process(client->context, COAP_IO_NO_WAIT);
}

int tradfri_coap_result(struct tradfri_request *request, size_t *reply_size) {
    if (!request->result) {
        int64_t now = monotonic_ms();
        if (now < 0)
            request->result = -1;
        else if (now >= request->deadline)
            request->result = -3;
    }
    *reply_size = request->received;
    return request->result;
}

void tradfri_coap_finish(struct tradfri_coap *client, struct tradfri_request *request) {
    unlink_request(client, request);
    free(request);
}

int tradfri_coap_request(struct tradfri_coap *client, const char *id,
                         const uint8_t *payload, size_t payload_size,
                         uint8_t *reply, size_t *reply_size,
                         uint32_t timeout_ms) {
    struct tradfri_request request = {0};
    if (!start_request(client, &request, id, payload, payload_size, reply,
                       *reply_size, timeout_ms))
        return -1;

    while (!tradfri_coap_result(&request, reply_size)) {
        int64_t now = monotonic_ms();
        if (now < 0 || coap_io_process(client->context,
                                      now >= request.deadline ? COAP_IO_NO_WAIT :
                                      (uint32_t)(request.deadline - now)) < 0)
            request.result = -1;
    }
    unlink_request(client, &request);
    return request.result;
}
