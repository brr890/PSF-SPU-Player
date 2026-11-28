#ifndef PSF1_TRACK_SCAN_H
#define PSF1_TRACK_SCAN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Psf1TrackScanState {
    uint32_t used_tracks;
    uint32_t selected_tracks;
    uint32_t muted_voices;
    uint32_t sequence_address;
    uint8_t driver_type;
    uint8_t detected;
    uint8_t voice_tracks[24]; /* 0: unknown; 1..32: sequence track + 1. */
} Psf1TrackScanState;

extern int psf1_track_scan_active;
/* Keep solo filtering active while the CPU observer rediscovers a sequence. */
extern int psf1_track_scan_filter_active;
extern int psf1_seqq_observer_active;
void psf1_track_scan_configure(int enabled, uint32_t selected_tracks);
void psf1_track_scan_reset(const uint8_t *ram);
void psf1_track_scan_poll(uint64_t sample_pos, uint32_t sony_sequence_address);
void psf1_track_scan_get_state(Psf1TrackScanState *out_state);
void psf1_track_scan_instruction(uint32_t opcode, const uint32_t *registers, uint32_t delay_register);
void psf1_track_scan_key_on(unsigned voice);
int psf1_track_scan_voice_gain(unsigned voice);

#ifdef __cplusplus
}
#endif

#endif
