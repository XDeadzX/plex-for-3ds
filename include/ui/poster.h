/**
 * poster.h - Background-loaded poster cache
 */
#ifndef PLEX3DS_POSTER_H
#define PLEX3DS_POSTER_H

#include <stdbool.h>
#include "api/plex.h"

/** Each frame: begin, list wanted thumbs (most important first), end.
 *  A worker thread fetches the first one not cached yet. */
void poster_wants_begin(void);
void poster_want(const px_session_t *session, const char *thumb);
void poster_wants_end(void);
/** Draw a cached poster fitted inside a size x size box. False if not ready. */
bool poster_draw(const char *thumb, float x, float y, float size);
void poster_cleanup(void);

#endif
