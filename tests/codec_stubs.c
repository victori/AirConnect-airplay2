/*
 *  Link stubs for codecs the automated harness does not exercise.
 *
 *  The pinned libcodecs encoder.c references FLAC, shine (mp3) and faac
 *  symbols unconditionally. The harness tests the wav path end to end; any
 *  call into a stubbed codec is a harness misuse and aborts loudly. Real
 *  codec parity is a manual gate against the pinned prebuilt libraries.
 *
 *  See LICENSE
 */

#include <stdio.h>
#include <stdlib.h>

#include "FLAC/stream_encoder.h"
#include "layer3.h"
#include "faac.h"

static void stub_die(const char *name) {
    fprintf(stderr, "codec_stubs: %s called but not linked in the harness\n",
            name);
    abort();
}

/* --- FLAC ---------------------------------------------------------------- */
FLAC_API FLAC__StreamEncoder *FLAC__stream_encoder_new(void) { stub_die(__func__); return NULL; }
FLAC_API FLAC__bool FLAC__stream_encoder_set_verify(FLAC__StreamEncoder *encoder, FLAC__bool value) { stub_die(__func__); return 0; }
FLAC_API FLAC__bool FLAC__stream_encoder_set_streamable_subset(FLAC__StreamEncoder *encoder, FLAC__bool value) { stub_die(__func__); return 0; }
FLAC_API FLAC__bool FLAC__stream_encoder_set_channels(FLAC__StreamEncoder *encoder, uint32_t value) { stub_die(__func__); return 0; }
FLAC_API FLAC__bool FLAC__stream_encoder_set_bits_per_sample(FLAC__StreamEncoder *encoder, uint32_t value) { stub_die(__func__); return 0; }
FLAC_API FLAC__bool FLAC__stream_encoder_set_sample_rate(FLAC__StreamEncoder *encoder, uint32_t value) { stub_die(__func__); return 0; }
FLAC_API FLAC__bool FLAC__stream_encoder_set_compression_level(FLAC__StreamEncoder *encoder, uint32_t value) { stub_die(__func__); return 0; }
FLAC_API FLAC__bool FLAC__stream_encoder_set_blocksize(FLAC__StreamEncoder *encoder, uint32_t value) { stub_die(__func__); return 0; }
FLAC_API FLAC__StreamEncoderInitStatus FLAC__stream_encoder_init_stream(FLAC__StreamEncoder *encoder, FLAC__StreamEncoderWriteCallback write_callback, FLAC__StreamEncoderSeekCallback seek_callback, FLAC__StreamEncoderTellCallback tell_callback, FLAC__StreamEncoderMetadataCallback metadata_callback, void *client_data) { stub_die(__func__); return 1; }
FLAC_API FLAC__bool FLAC__stream_encoder_process_interleaved(FLAC__StreamEncoder *encoder, const FLAC__int32 samples[], uint32_t frames) { stub_die(__func__); return 0; }
FLAC_API FLAC__bool FLAC__stream_encoder_finish(FLAC__StreamEncoder *encoder) { stub_die(__func__); return 0; }
FLAC_API void FLAC__stream_encoder_delete(FLAC__StreamEncoder *encoder) { stub_die(__func__); }

/* --- shine (mp3) ----------------------------------------------------------- */
void shine_set_config_mpeg_defaults(shine_mpeg_t *mpeg) { stub_die(__func__); }
int shine_check_config(int freq, int bitr) { stub_die(__func__); return -1; }
shine_t shine_initialise(shine_config_t *config) { stub_die(__func__); return NULL; }
int shine_samples_per_pass(shine_t s) { stub_die(__func__); return 0; }
unsigned char *shine_encode_buffer_interleaved(shine_t s, int16_t *data, int *written) { stub_die(__func__); return NULL; }
unsigned char *shine_flush(shine_t s, int *written) { stub_die(__func__); return NULL; }
void shine_close(shine_t s) { stub_die(__func__); }

/* --- faac (aac) ------------------------------------------------------------ */
int faacEncGetVersion(char **faac_id_string, char **faac_copyright_string) { stub_die(__func__); return 0; }
faacEncConfigurationPtr faacEncGetCurrentConfiguration(faacEncHandle hEncoder) { stub_die(__func__); return NULL; }
int faacEncSetConfiguration(faacEncHandle hEncoder, faacEncConfigurationPtr config) { stub_die(__func__); return 0; }
faacEncHandle faacEncOpen(unsigned long sampleRate, unsigned int numChannels, unsigned long *numsamples, unsigned long *maxframes) { stub_die(__func__); return NULL; }
int faacEncEncode(faacEncHandle hEncoder, int32_t *inputBuffer, unsigned int samplesInput, unsigned char *outputBuffer, unsigned int bufferSize) { stub_die(__func__); return 0; }
int faacEncClose(faacEncHandle hEncoder) { stub_die(__func__); return 0; }
