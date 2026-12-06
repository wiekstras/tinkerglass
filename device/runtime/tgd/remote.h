#ifndef TGD_REMOTE_H
#define TGD_REMOTE_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#include "tgc.h"

#define REMOTE_KID_LEN 8
#define REMOTE_KEY_LEN 32
#define REMOTE_NONCE_LEN 32
#define REMOTE_MAC_LEN 32
#define REMOTE_AEAD_TAG_LEN 16
#define REMOTE_LABEL_LEN 48
#define REMOTE_CHUNK 32768

typedef struct {
    uint8_t kid[REMOTE_KID_LEN];
    uint8_t key[REMOTE_KEY_LEN];
    long created;
    char label[REMOTE_LABEL_LEN];
} remote_key;

typedef struct {
    uint32_t addr;
    uint32_t mask;
} remote_if;

extern volatile sig_atomic_t tgd_remote_stop;

int remote_keys_load(remote_key *out, int max);
int remote_keys_find(const uint8_t kid[REMOTE_KID_LEN], remote_key *out);
void remote_hex(const uint8_t *p, size_t n, char *out);
int remote_unhex(const char *s, uint8_t *out, size_t n);

int remote_peer_ok(uint32_t peer, const remote_if *ifs, int n);

void remote_serve_conn(int fd);

int remote_stop_running(void);

int cmd_remote(int argc, char **argv);

#endif
