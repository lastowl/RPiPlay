#ifndef FAIRPLAY_H
#define FAIRPLAY_H

#include "logger.h"

typedef struct fairplay_s fairplay_t;

fairplay_t *fairplay_init(logger_t *logger);
/* Version 2 (Mac Music's classic audio) is refused unless enabled. */
void fairplay_allow_v2(fairplay_t *fp, int allow);
void fairplay_reset(fairplay_t *fp);
enum { FAIRPLAY_OUT_OF_SEQUENCE = -2, FAIRPLAY_INTERNAL = -3 };
int fairplay_setup(fairplay_t *fp, const unsigned char req[16], unsigned char res[142]);
int fairplay_handshake(fairplay_t *fp, const unsigned char req[164], unsigned char res[32]);
int fairplay_decrypt(fairplay_t *fp, const unsigned char input[72], unsigned char output[16]);
void fairplay_destroy(fairplay_t *fp);

#endif
