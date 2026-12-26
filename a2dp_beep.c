/*
 * Copyright (C) 2016 BlueKitchen GmbH
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holders nor the names of
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 * 4. Any redistribution, use, or modification is done solely for
 *    personal benefit and not for any commercial purpose or for
 *    monetary gain.
 *
 * THIS SOFTWARE IS PROVIDED BY BLUEKITCHEN GMBH AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL BLUEKITCHEN
 * GMBH OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
 * THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * Please inquire about commercial licensing options at
 * contact@bluekitchen-gmbh.com
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "btstack.h"
#include "classic/a2dp_source.h"
#include "classic/btstack_sbc_bluedroid.h"
#include "pico/stdio.h"
#include "pico/time.h"

#include "a2dp_beep.h"

#define AUDIO_TIMER_INTERVAL_MS 1
#define AUDIO_CHANNELS 2
#define SBC_STORAGE_SIZE 1024
#define SBC_MAX_FRAME_SIZE 256
#define PCM_RING_FRAMES 32768
#define PCM_CHUNK_FRAMES 8192
#define PCM_CHUNK_BYTES (PCM_CHUNK_FRAMES * AUDIO_CHANNELS * 2)
#define PCM_SYNC_SIZE 4
#define PCM_HEADER_SIZE 4

static const uint8_t sbc_codec_capabilities[] = {
    ((AVDTP_SBC_44100 | AVDTP_SBC_48000) << 4) | AVDTP_SBC_STEREO,
    0xff,
    2,
    32
};

static uint8_t sdp_a2dp_service_buffer[160];
static uint8_t sbc_codec_configuration[4];
static avdtp_stream_endpoint_t *local_stream_endpoint;
static btstack_timer_source_t audio_timer;
static btstack_sbc_encoder_bluedroid_t sbc_encoder_state;
static const btstack_sbc_encoder_t *sbc_encoder;
static bd_addr_t target_address;
static uint16_t a2dp_cid;
static uint8_t local_seid;
static uint16_t sample_rate;
static uint16_t samples_per_sbc_frame;
static uint16_t sbc_frame_size;
static uint16_t sbc_storage_count;
static uint16_t max_media_payload_size;
static uint8_t sbc_storage[SBC_STORAGE_SIZE];
static uint8_t encoded_sbc_frame[SBC_MAX_FRAME_SIZE];
static int16_t pcm_ring[PCM_RING_FRAMES * AUDIO_CHANNELS];
static uint8_t pcm_chunk[PCM_CHUNK_BYTES];
static uint8_t pcm_frame_count_header[PCM_HEADER_SIZE];
static uint8_t pcm_sync_match;
static uint32_t samples_ready;
static uint32_t sample_remainder;
static uint32_t rtp_timestamp;
static uint32_t last_audio_tick_ms;
static uint32_t last_wav_ready_log_ms;
static uint32_t pcm_total_frames;
static uint32_t pcm_frames_requested;
static uint32_t pcm_frames_received;
static uint32_t pcm_frames_played;
static uint32_t pcm_ring_read_frame;
static uint32_t pcm_ring_write_frame;
static uint32_t pcm_ring_count;
static uint32_t pcm_request_frames;
static uint32_t pcm_request_bytes_received;
static uint32_t media_packets_sent;
static uint32_t media_rate_start_ms;
static uint32_t media_rate_start_frames;
static uint32_t media_rate_start_received_frames;
static uint32_t pcm_min_ring_window;
static uint32_t sbc_encode_us_window;
static uint32_t media_request_time_us;
static uint32_t media_send_wait_us_window;
static uint32_t audio_timer_calls_window;
static uint32_t audio_no_pcm_calls_window;
static uint32_t audio_no_clock_calls_window;
static uint32_t audio_send_pending_calls_window;
static uint8_t pcm_header_bytes_received;
static bool initialized;
static bool connection_started;
static bool packet_requested;
static bool pcm_metadata_received;
static bool pcm_header_sync_found;
static bool pcm_request_pending;
static bool pcm_playback_complete;
static bool pcm_input_failed;
static bool encoder_configured;
static bool audio_timer_diagnostic_printed;

static void request_media_packet(void) {
    packet_requested = true;
    media_request_time_us = time_us_32();
    a2dp_source_stream_endpoint_request_can_send_now(a2dp_cid, local_seid);
}

static void request_pcm_chunk_if_possible(void) {
    if (!pcm_metadata_received || pcm_input_failed || pcm_request_pending ||
        pcm_frames_requested >= pcm_total_frames) {
        return;
    }

    uint32_t free_frames = PCM_RING_FRAMES - pcm_ring_count;
    uint32_t remaining_frames = pcm_total_frames - pcm_frames_requested;
    uint32_t request_frames = remaining_frames < PCM_CHUNK_FRAMES
                                  ? remaining_frames
                                  : PCM_CHUNK_FRAMES;
    if (free_frames < request_frames) {
        return;
    }

    pcm_request_frames = request_frames;
    pcm_request_bytes_received = 0;
    pcm_request_pending = true;
    pcm_frames_requested += request_frames;
    printf("PCM_REQ %lu\n", (unsigned long)request_frames);
}

static void finish_pcm_chunk(void) {
    for (uint32_t frame = 0; frame < pcm_request_frames; frame++) {
        uint32_t byte = frame * AUDIO_CHANNELS * 2;
        uint16_t left = (uint16_t)pcm_chunk[byte] |
                        ((uint16_t)pcm_chunk[byte + 1] << 8);
        uint16_t right = (uint16_t)pcm_chunk[byte + 2] |
                         ((uint16_t)pcm_chunk[byte + 3] << 8);
        uint32_t ring_index = pcm_ring_write_frame * AUDIO_CHANNELS;
        pcm_ring[ring_index] = (int16_t)left;
        pcm_ring[ring_index + 1] = (int16_t)right;
        pcm_ring_write_frame = (pcm_ring_write_frame + 1) % PCM_RING_FRAMES;
    }

    pcm_ring_count += pcm_request_frames;
    pcm_frames_received += pcm_request_frames;
    pcm_request_pending = false;
}

static bool consume_pcm_header_byte(uint8_t byte) {
    if (!pcm_header_sync_found) {
        static const uint8_t sync[PCM_SYNC_SIZE] = {'P', 'C', 'M', '1'};
        if (byte == sync[pcm_sync_match]) {
            pcm_sync_match++;
            if (pcm_sync_match == PCM_SYNC_SIZE) {
                pcm_header_sync_found = true;
                pcm_sync_match = 0;
                pcm_header_bytes_received = 0;
            }
        } else {
            pcm_sync_match = byte == sync[0] ? 1 : 0;
        }
        return true;
    }

    pcm_frame_count_header[pcm_header_bytes_received++] = byte;
    if (pcm_header_bytes_received != PCM_HEADER_SIZE) {
        return true;
    }

    pcm_total_frames = (uint32_t)pcm_frame_count_header[0] |
                       ((uint32_t)pcm_frame_count_header[1] << 8) |
                       ((uint32_t)pcm_frame_count_header[2] << 16) |
                       ((uint32_t)pcm_frame_count_header[3] << 24);
    if (pcm_total_frames == 0) {
        pcm_input_failed = true;
        printf("PCM input rejected: empty WAV\n");
        return false;
    }

    pcm_metadata_received = true;
    printf("PCM_ACCEPTED %lu frames at %u Hz stereo\n",
           (unsigned long)pcm_total_frames, sample_rate);
    request_pcm_chunk_if_possible();
    return true;
}

static bool consume_pcm_payload_byte(uint8_t byte) {
    if (!pcm_request_pending) {
        return false;
    }

    pcm_chunk[pcm_request_bytes_received++] = byte;
    if (pcm_request_bytes_received == pcm_request_frames * AUDIO_CHANNELS * 2) {
        finish_pcm_chunk();
        request_pcm_chunk_if_possible();
    }
    return true;
}

static bool consume_pcm_input_byte(uint8_t byte) {
    if (!pcm_metadata_received) {
        return consume_pcm_header_byte(byte);
    }
    return consume_pcm_payload_byte(byte);
}

static void poll_pcm_input(void) {
    char input[256];
    while (!pcm_input_failed) {
        int bytes_read = stdio_get_until(input, (int)sizeof(input), get_absolute_time());
        if (bytes_read <= 0) {
            break;
        }

        for (int i = 0; i < bytes_read; i++) {
            if (!consume_pcm_input_byte((uint8_t)input[i])) {
                return;
            }
        }
    }
}

static uint32_t update_audio_sample_clock(void) {
    uint32_t now = btstack_run_loop_get_time_ms();
    uint32_t elapsed_ms = now - last_audio_tick_ms;
    last_audio_tick_ms = now;
    uint32_t new_samples = elapsed_ms * sample_rate + sample_remainder;
    samples_ready += new_samples / 1000;
    sample_remainder = new_samples % 1000;

    uint32_t max_samples_ready = sample_rate / 100 + samples_per_sbc_frame;
    if (samples_ready > max_samples_ready) {
        samples_ready = max_samples_ready;
    }

    if (!audio_timer_diagnostic_printed) {
        printf("A2DP audio timer active: %lu ms elapsed, %lu samples ready, %u samples/frame\n",
               (unsigned long)elapsed_ms, (unsigned long)samples_ready,
               samples_per_sbc_frame);
        audio_timer_diagnostic_printed = true;
    }

    return now;
}

static void service_pcm_input(uint32_t now) {
    poll_pcm_input();
    if (pcm_ring_count < pcm_min_ring_window) {
        pcm_min_ring_window = pcm_ring_count;
    }
    request_pcm_chunk_if_possible();

    if (!pcm_metadata_received && !pcm_input_failed &&
        now - last_wav_ready_log_ms >= 1000) {
        printf("WAV_READY %u 2 16\n", sample_rate);
        last_wav_ready_log_ms = now;
    }
}

static bool pcm_frame_ready(void) {
    if (samples_ready < samples_per_sbc_frame) {
        audio_no_clock_calls_window++;
        return false;
    }

    bool final_partial_frame = pcm_metadata_received &&
                               pcm_frames_received == pcm_total_frames &&
                               pcm_ring_count > 0 &&
                               pcm_ring_count < samples_per_sbc_frame;
    if (pcm_ring_count < samples_per_sbc_frame && !final_partial_frame) {
        audio_no_pcm_calls_window++;
        return false;
    }

    return true;
}

static bool encode_next_pcm_frame(void) {
    int16_t pcm_frame[256];
    uint16_t valid_frames = pcm_ring_count < samples_per_sbc_frame
                                ? (uint16_t)pcm_ring_count
                                : samples_per_sbc_frame;
    for (uint16_t i = 0; i < samples_per_sbc_frame; i++) {
        if (i < valid_frames) {
            uint32_t ring_index = pcm_ring_read_frame * AUDIO_CHANNELS;
            pcm_frame[i * AUDIO_CHANNELS] = pcm_ring[ring_index];
            pcm_frame[i * AUDIO_CHANNELS + 1] = pcm_ring[ring_index + 1];
            pcm_ring_read_frame = (pcm_ring_read_frame + 1) % PCM_RING_FRAMES;
        } else {
            pcm_frame[i * AUDIO_CHANNELS] = 0;
            pcm_frame[i * AUDIO_CHANNELS + 1] = 0;
        }
    }
    pcm_ring_count -= valid_frames;
    pcm_frames_played += valid_frames;
    samples_ready -= samples_per_sbc_frame;

    uint32_t encode_start_us = time_us_32();
    uint8_t status = sbc_encoder->encode_signed_16(
        &sbc_encoder_state, pcm_frame, encoded_sbc_frame);
    sbc_encode_us_window += time_us_32() - encode_start_us;
    if (status != ERROR_CODE_SUCCESS) {
        printf("SBC frame encoding failed (status 0x%02x)\n", status);
        return false;
    }

    uint16_t encoded_frame_size = sbc_encoder->sbc_buffer_length(&sbc_encoder_state);
    if (encoded_frame_size == 0 || encoded_frame_size > sizeof(encoded_sbc_frame)) {
        printf("SBC encoder returned invalid frame size %u\n", encoded_frame_size);
        return false;
    }
    if (sbc_storage_count + encoded_frame_size + 1 > max_media_payload_size ||
        sbc_storage_count + encoded_frame_size + 1 > sizeof(sbc_storage)) {
        printf("SBC frame (%u bytes) does not fit media payload (%u bytes)\n",
               encoded_frame_size, max_media_payload_size);
        return false;
    }

    sbc_frame_size = encoded_frame_size;
    memcpy(&sbc_storage[1 + sbc_storage_count], encoded_sbc_frame, sbc_frame_size);
    sbc_storage_count += sbc_frame_size;
    pcm_playback_complete = pcm_metadata_received &&
                            pcm_frames_played >= pcm_total_frames;
    return true;
}

static bool encode_ready_pcm_frames(void) {
    while (!pcm_playback_complete) {
        if (!pcm_frame_ready()) {
            break;
        }
        if (sbc_frame_size != 0 &&
            (sbc_storage_count + sbc_frame_size + 1 > max_media_payload_size ||
             sbc_storage_count + sbc_frame_size + 1 > sizeof(sbc_storage))) {
            request_media_packet();
            return false;
        }
        if (!encode_next_pcm_frame()) {
            return false;
        }
    }
    return true;
}

static void audio_timer_handler(struct btstack_timer_source *timer) {
    audio_timer_calls_window++;
    btstack_run_loop_set_timer(timer, AUDIO_TIMER_INTERVAL_MS);
    btstack_run_loop_add_timer(timer);

    uint32_t now = update_audio_sample_clock();
    service_pcm_input(now);

    if (packet_requested) {
        audio_send_pending_calls_window++;
        return;
    }

    if (!encode_ready_pcm_frames()) {
        return;
    }
    if (sbc_storage_count > 0 && pcm_playback_complete) {
        request_media_packet();
    }
}

static void report_audio_throughput(uint32_t now) {
    uint32_t elapsed_ms = now - media_rate_start_ms;
    uint32_t consumed_frames = pcm_frames_played - media_rate_start_frames;
    uint32_t received_frames = pcm_frames_received - media_rate_start_received_frames;
    uint32_t sample_rate_hz = elapsed_ms > 0
                                  ? consumed_frames * 1000 / elapsed_ms
                                  : 0;
    uint32_t receive_rate_hz = elapsed_ms > 0
                                   ? received_frames * 1000 / elapsed_ms
                                   : 0;
    printf("A2DP throughput: played %lu (%lu Hz), USB %lu (%lu Hz), min ring %lu/%u, %lu ms, SBC %lu us, send wait %lu us, timers %lu, no PCM %lu, no clock %lu, send pending %lu\n",
           (unsigned long)consumed_frames,
           (unsigned long)sample_rate_hz,
           (unsigned long)received_frames,
           (unsigned long)receive_rate_hz,
           (unsigned long)pcm_min_ring_window,
           PCM_RING_FRAMES,
           (unsigned long)elapsed_ms,
           (unsigned long)sbc_encode_us_window,
           (unsigned long)media_send_wait_us_window,
           (unsigned long)audio_timer_calls_window,
           (unsigned long)audio_no_pcm_calls_window,
           (unsigned long)audio_no_clock_calls_window,
           (unsigned long)audio_send_pending_calls_window);

    media_rate_start_ms = now;
    media_rate_start_frames = pcm_frames_played;
    media_rate_start_received_frames = pcm_frames_received;
    pcm_min_ring_window = PCM_RING_FRAMES;
    sbc_encode_us_window = 0;
    media_send_wait_us_window = 0;
    audio_timer_calls_window = 0;
    audio_no_pcm_calls_window = 0;
    audio_no_clock_calls_window = 0;
    audio_send_pending_calls_window = 0;
}

static void send_media_packet(void) {
    if (sbc_storage_count == 0 || sbc_frame_size == 0) {
        packet_requested = false;
        return;
    }

    uint8_t frame_count = sbc_storage_count / sbc_frame_size;
    sbc_storage[0] = frame_count;
    uint8_t status = a2dp_source_stream_send_media_payload_rtp(
        a2dp_cid, local_seid, 0, rtp_timestamp, sbc_storage,
        sbc_storage_count + 1);
    media_send_wait_us_window += time_us_32() - media_request_time_us;
    media_packets_sent++;
    if (status != ERROR_CODE_SUCCESS || media_packets_sent == 1) {
        printf("A2DP media packet %lu: %u SBC frames, %u bytes (status 0x%02x, PCM %lu/%lu)\n",
               (unsigned long)media_packets_sent, frame_count, sbc_storage_count + 1,
               status, (unsigned long)pcm_frames_played, (unsigned long)pcm_total_frames);
    }
    if (media_packets_sent % 100 == 0) {
        report_audio_throughput(btstack_run_loop_get_time_ms());
    }

    rtp_timestamp += frame_count * samples_per_sbc_frame;
    sbc_storage_count = 0;
    packet_requested = false;

    if (pcm_playback_complete) {
        status = a2dp_source_pause_stream(a2dp_cid, local_seid);
        printf("PCM sent; pausing A2DP stream (status 0x%02x)\n", status);
    }
}

static void configure_sbc_encoder(const uint8_t *packet) {
    uint8_t channel_mode = a2dp_subevent_signaling_media_codec_sbc_configuration_get_channel_mode(packet);
    btstack_sbc_channel_mode_t encoder_channel_mode;
    switch (channel_mode) {
        case AVDTP_CHANNEL_MODE_JOINT_STEREO:
            encoder_channel_mode = SBC_CHANNEL_MODE_JOINT_STEREO;
            break;
        case AVDTP_CHANNEL_MODE_STEREO:
            encoder_channel_mode = SBC_CHANNEL_MODE_STEREO;
            break;
        default:
            printf("A2DP sink selected unsupported channel mode %u\n", channel_mode);
            return;
    }

    sample_rate = a2dp_subevent_signaling_media_codec_sbc_configuration_get_sampling_frequency(packet);
    uint8_t block_length = a2dp_subevent_signaling_media_codec_sbc_configuration_get_block_length(packet);
    uint8_t subbands = a2dp_subevent_signaling_media_codec_sbc_configuration_get_subbands(packet);
    uint8_t bitpool = a2dp_subevent_signaling_media_codec_sbc_configuration_get_max_bitpool_value(packet);
    uint8_t allocation = a2dp_subevent_signaling_media_codec_sbc_configuration_get_allocation_method(packet) - 1;

    sbc_encoder = btstack_sbc_encoder_bluedroid_init_instance(&sbc_encoder_state);
    uint8_t status = sbc_encoder->configure(&sbc_encoder_state, SBC_MODE_STANDARD,
                                            block_length, subbands,
                                            (btstack_sbc_allocation_method_t)allocation,
                                            sample_rate, bitpool,
                                            encoder_channel_mode);
    if (status != ERROR_CODE_SUCCESS) {
        encoder_configured = false;
        printf("SBC encoder configuration failed (status 0x%02x)\n", status);
        return;
    }

    samples_per_sbc_frame = sbc_encoder->num_audio_frames(&sbc_encoder_state);
    sbc_frame_size = sbc_encoder->sbc_buffer_length(&sbc_encoder_state);
    encoder_configured = true;
        printf("A2DP SBC configured at %u Hz, %u PCM samples/frame, bitpool %u\n",
            sample_rate, samples_per_sbc_frame,
            a2dp_subevent_signaling_media_codec_sbc_configuration_get_max_bitpool_value(packet));
}

    static void handle_stream_established(const uint8_t *packet) {
        uint8_t status = a2dp_subevent_stream_established_get_status(packet);
        if (status != ERROR_CODE_SUCCESS) {
            printf("A2DP stream establishment failed (status 0x%02x)\n", status);
            return;
        }

        a2dp_cid = a2dp_subevent_stream_established_get_a2dp_cid(packet);
        local_seid = a2dp_subevent_stream_established_get_local_seid(packet);
        printf("A2DP stream established (cid 0x%04x, local SEID %u, remote SEID %u)\n",
               a2dp_cid, local_seid,
               a2dp_subevent_stream_established_get_remote_seid(packet));

        int payload_size = a2dp_max_media_payload_size(a2dp_cid, local_seid);
        if (payload_size <= 1) {
            printf("A2DP media payload unavailable (%d bytes)\n", payload_size);
            return;
        }
        if (payload_size > (int)sizeof(sbc_storage)) {
            payload_size = sizeof(sbc_storage);
        }
        max_media_payload_size = (uint16_t)payload_size;
        printf("A2DP media payload limit: %u bytes\n", max_media_payload_size);

        status = a2dp_source_start_stream(a2dp_cid, local_seid);
        printf("A2DP start-stream request status 0x%02x\n", status);
    }

    static void start_pcm_playback(void) {
        if (!encoder_configured || sample_rate == 0 || samples_per_sbc_frame == 0) {
            printf("Cannot start audio: invalid SBC encoder configuration\n");
            return;
        }

        samples_ready = 0;
        sample_remainder = 0;
        rtp_timestamp = 0;
        sbc_storage_count = 0;
        pcm_total_frames = 0;
        pcm_frames_requested = 0;
        pcm_frames_received = 0;
        pcm_frames_played = 0;
        pcm_ring_read_frame = 0;
        pcm_ring_write_frame = 0;
        pcm_ring_count = 0;
        pcm_request_frames = 0;
        pcm_request_bytes_received = 0;
        pcm_header_bytes_received = 0;
        pcm_sync_match = 0;
        pcm_metadata_received = false;
        pcm_header_sync_found = false;
        pcm_request_pending = false;
        pcm_playback_complete = false;
        pcm_input_failed = false;
        media_packets_sent = 0;
        sbc_encode_us_window = 0;
        media_send_wait_us_window = 0;
        audio_timer_calls_window = 0;
        media_rate_start_received_frames = 0;
        pcm_min_ring_window = PCM_RING_FRAMES;
        audio_no_pcm_calls_window = 0;
        audio_no_clock_calls_window = 0;
        audio_send_pending_calls_window = 0;
        media_rate_start_ms = btstack_run_loop_get_time_ms();
        media_rate_start_frames = 0;
        packet_requested = false;
        last_audio_tick_ms = btstack_run_loop_get_time_ms();
        last_wav_ready_log_ms = last_audio_tick_ms - 1000;
        audio_timer_diagnostic_printed = false;
        btstack_run_loop_set_timer_handler(&audio_timer, audio_timer_handler);
        btstack_run_loop_set_timer(&audio_timer, AUDIO_TIMER_INTERVAL_MS);
        btstack_run_loop_add_timer(&audio_timer);
        printf("A2DP stream started; waiting for stereo WAV over USB\n");
    }

static void a2dp_packet_handler(uint8_t packet_type, uint16_t channel,
                                uint8_t *packet, uint16_t size) {
    UNUSED(channel);
    UNUSED(size);
    if (packet_type != HCI_EVENT_PACKET ||
        hci_event_packet_get_type(packet) != HCI_EVENT_A2DP_META) {
        return;
    }

    uint8_t status;
    switch (hci_event_a2dp_meta_get_subevent_code(packet)) {
        case A2DP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED:
            status = a2dp_subevent_signaling_connection_established_get_status(packet);
            printf("A2DP signaling connection %s (status 0x%02x)\n",
                   status == ERROR_CODE_SUCCESS ? "established" : "failed", status);
            break;
        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CONFIGURATION:
            configure_sbc_encoder(packet);
            break;
        case A2DP_SUBEVENT_STREAM_ESTABLISHED:
            handle_stream_established(packet);
            break;
        case A2DP_SUBEVENT_STREAM_STARTED:
            start_pcm_playback();
            break;
        case A2DP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW:
            send_media_packet();
            break;
        case A2DP_SUBEVENT_STREAM_SUSPENDED:
            btstack_run_loop_remove_timer(&audio_timer);
            printf("A2DP stream suspended\n");
            if (pcm_playback_complete) {
                printf("PCM_DONE\n");
            }
            break;
        case A2DP_SUBEVENT_COMMAND_REJECTED:
            printf("A2DP command rejected\n");
            break;
        default:
            break;
    }
}

int a2dp_beep_init(void) {
    l2cap_init();
    sdp_init();
    a2dp_source_init();
    a2dp_source_register_packet_handler(&a2dp_packet_handler);

    local_stream_endpoint = a2dp_source_create_stream_endpoint(
        AVDTP_AUDIO, AVDTP_CODEC_SBC,
        sbc_codec_capabilities, sizeof(sbc_codec_capabilities),
        sbc_codec_configuration, sizeof(sbc_codec_configuration));
    if (local_stream_endpoint == NULL) {
        printf("Could not create A2DP SBC stream endpoint\n");
        return ERROR_CODE_MEMORY_CAPACITY_EXCEEDED;
    }

    local_seid = avdtp_local_seid(local_stream_endpoint);
    avdtp_set_preferred_sampling_frequency(local_stream_endpoint, 44100);
    a2dp_source_create_sdp_record(sdp_a2dp_service_buffer,
                                  sdp_create_service_record_handle(),
                                  AVDTP_SOURCE_FEATURE_MASK_PLAYER,
                                  "Pico Beep", "Pico");
    sdp_register_service(sdp_a2dp_service_buffer);
    initialized = true;
    return ERROR_CODE_SUCCESS;
}

uint8_t a2dp_beep_start(const bd_addr_t address) {
    if (!initialized || connection_started) {
        return ERROR_CODE_COMMAND_DISALLOWED;
    }

    memcpy(target_address, address, sizeof(bd_addr_t));
    uint8_t status = a2dp_source_establish_stream(target_address, &a2dp_cid);
    if (status == ERROR_CODE_SUCCESS) {
        connection_started = true;
        printf("Starting A2DP source connection to %s\n", bd_addr_to_str(target_address));

        
    } else {
        printf("A2DP source request failed (status 0x%02x)\n", status);
    }
    return status;
}