#pragma once

#include "host/tr_host.h"
#include "tailhttp/tailhttp.h"

#include <sys/types.h>

enum { TR_PROMPT_DENY = 10, TR_PROMPT_ONCE, TR_PROMPT_TRUST };

int tr_prompt_dialog(int argc, char **argv);
bool tr_prompt_available(void);
pid_t tr_prompt_open(const char *name, const char *ip);
bool tr_direct_tls_init(tr_host_t *host);
void tr_direct_destroy(tr_host_t *host);
void tr_direct_reset_locked(tr_host_t *host);
bool tr_direct_poll_locked(tr_host_t *host);
bool tr_direct_authorize(tr_host_t *host, tailhttp_conn_t *conn, tailhttp_req_t *req,
                         bool local_status, uint64_t *gen);
bool tr_direct_valid_locked(tr_host_t *host, const char *id, const char *ip);
bool tr_direct_can_offer_locked(tr_host_t *host, const char *id);
void tr_direct_bind_locked(tr_host_t *host, const char *id, const char *sid);
void tr_direct_end_locked(tr_host_t *host, const char *id, const char *sid);

int tr_direct_credentials(const char *revoke);
bool tr_credential_store(const char *id, const char *secret, const char *name);
bool tr_credential_exists(const char *id);
bool tr_credential_verify(const char *id, const char *secret);
bool tr_host_generate_random_hex(char *out, size_t bytes);
