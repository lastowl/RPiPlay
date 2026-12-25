/* Private queue state helpers. Include after the raop_conn_t definition. */
#ifndef RPIPLAY_QUEUE_STATE_H
#define RPIPLAY_QUEUE_STATE_H

#include <stdio.h>

static void queue_set_identity(raop_conn_t *c, const char *uuid)
{
    /* A replacement can omit its UUID. Session identity outlives the item. */
    snprintf(c->item_uuid, sizeof(c->item_uuid), "%s", uuid ? uuid : "");
    if (uuid && !c->session_id[0])
        snprintf(c->session_id, sizeof(c->session_id), "%s", uuid);
}

#ifdef RPIPLAY_WEBOS
static void queue_reset_progress(raop_conn_t *c)
{
    /* Late playbackInfo requests must not see the previous timeline.
     * Keep the item and owner for replies until a replacement arrives. */
    c->rate = c->position = c->duration = c->buffered = 0;
    c->perch_ready = 0;
    c->perch_used = 0;
}
#endif

#endif
