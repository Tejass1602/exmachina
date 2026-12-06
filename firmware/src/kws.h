#ifndef KWS_H
#define KWS_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize KWS module */
void kws_init(void);

/* Process a 10ms frame (160 samples @ 16kHz 16-bit mono).
 * Returns true if voice activity detected and probe should be triggered. */
bool kws_process_frame(const int16_t *pcm, size_t n);

/* Trigger rail probe (defined in main.c) */
void probe_read_rail(void);

#ifdef __cplusplus
}
#endif

#endif /* KWS_H */