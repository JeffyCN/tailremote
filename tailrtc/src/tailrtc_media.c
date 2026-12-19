#include "tailrtc_internal.h"

#include <errno.h>
#include <string.h>

int tailrtc_maybe_send_rtcp_sr(tailrtc_t *rtc)
{
    if (!atomic_load_explicit(&rtc->connected, memory_order_acquire) || !rtc->has_remote_addr) {
        return 0;
    }

    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return 0;
    }

    int sent_count = 0;
    _Alignas(4) uint8_t sr_buf[128];
    int sr_len = 0;

    tailrtc_mutex_lock(&rtc->send_lock);
    if (rtc->rtp_sender.packets_sent > 0) {
        sr_len = tailrtc_rtcp_build_sr(&rtc->rtp_sender,
                                       tailrtc_now_unix_us(),
                                       tailrtc_now_ms(),
                                       sr_buf,
                                       sizeof(sr_buf));
    }
    tailrtc_mutex_unlock(&rtc->send_lock);

    if (sr_len > 0) {
        int rc = tailrtc_srtp_protect_rtcp(srtp, sr_buf, &sr_len, (int)sizeof(sr_buf));
        if (rc == 0) {
            (void)tailrtc_sendto(rtc->sock, sr_buf, (size_t)sr_len, 0,
                         (const struct sockaddr *)&rtc->remote_addr,
                         rtc->remote_addr_len);
            tailrtc_mutex_lock(&rtc->stats_lock);
            rtc->rtcp_sr_sent++;
            tailrtc_mutex_unlock(&rtc->stats_lock);
            sent_count++;
        }
    }

    /* Emit audio RTCP SR (48 kHz clock) independently when audio is active */
    if (rtc->audio_rtp_sender.packets_sent > 0) {
        _Alignas(4) uint8_t asr_buf[128];
        int asr_len = tailrtc_rtcp_build_sr_clock(&rtc->audio_rtp_sender,
                                                  48000u,
                                                  tailrtc_now_unix_us(),
                                                  tailrtc_now_ms(),
                                                  asr_buf,
                                                  sizeof(asr_buf));
        if (asr_len > 0 &&
            tailrtc_srtp_protect_rtcp(srtp, asr_buf, &asr_len, (int)sizeof(asr_buf)) == 0) {
            (void)tailrtc_sendto(rtc->sock, asr_buf, (size_t)asr_len, 0,
                         (const struct sockaddr *)&rtc->remote_addr,
                         rtc->remote_addr_len);
            tailrtc_mutex_lock(&rtc->stats_lock);
            rtc->rtcp_sr_sent++;
            tailrtc_mutex_unlock(&rtc->stats_lock);
            sent_count++;
        }
    }

    return sent_count;
}

static void compute_pacer_params(const tailrtc_t *rtc,
                                 double *out_pacing_bps,
                                 double *out_max_burst_bytes)
{
    double target_bps = (double)(rtc->bwe.target_bps > 0 ? rtc->bwe.target_bps : 4000000u);
    int in_overuse = (rtc->bwe.bw_state == TAILRTC_BW_OVERUSE || rtc->bwe.rate_state == 2);
    double pacing_mult = in_overuse ? 1.25 : (rtc->bwe.had_overuse ? 1.75 : 2.5);
    double pacing_floor = in_overuse ? 1000000.0 : (rtc->bwe.had_overuse ? 1500000.0 : 2500000.0);
    double pacing_bps = target_bps * pacing_mult;
    if (pacing_bps < pacing_floor) {
        pacing_bps = pacing_floor;
    }
    double max_burst_bytes;
    if (in_overuse) {
        double floor_bytes = (target_bps / 8.0) * 0.060;
        if (floor_bytes > 24576.0) floor_bytes = 24576.0;
        if (floor_bytes < 8192.0) floor_bytes = 8192.0;
        max_burst_bytes = (pacing_bps / 8.0) * 0.015;
        if (max_burst_bytes < floor_bytes) {
            max_burst_bytes = floor_bytes;
        }
    } else if (!rtc->bwe.had_overuse) {
        double clean_floor = (rtc->io_rtt_ms < 15.0) ? 262144.0 : 24576.0;
        max_burst_bytes = (pacing_bps / 8.0) * 0.040;
        if (max_burst_bytes < clean_floor) {
            max_burst_bytes = clean_floor;
        }
        if (rtc->io_rtt_ms >= 15.0 && max_burst_bytes > 32768.0) {
            max_burst_bytes = 32768.0;
        }
    } else {
        /* After congestion has been observed, scale burst floor with target_bps so
         * low-bitrate bottlenecks (e.g. 2 Mbps) aren't flooded by 64 KB spikes. */
        double floor_bytes = (target_bps / 8.0) * 0.060;
        if (floor_bytes > 65536.0) floor_bytes = 65536.0;
        if (floor_bytes < 12288.0) floor_bytes = 12288.0;
        max_burst_bytes = (pacing_bps / 8.0) * 0.040;
        if (max_burst_bytes < floor_bytes) {
            max_burst_bytes = floor_bytes;
        }
    }
    if (out_pacing_bps) {
        *out_pacing_bps = pacing_bps;
    }
    if (out_max_burst_bytes) {
        *out_max_burst_bytes = max_burst_bytes;
    }
}

static void handle_nack_retransmissions(tailrtc_t *rtc,
                                        const uint16_t *seqs,
                                        size_t seq_count)
{
    if (rtc->offer.rtx_pt == 0 || !rtc->has_remote_addr ||
        !atomic_load_explicit(&rtc->connected, memory_order_acquire)) {
        return;
    }
    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return;
    }

    double max_burst_bytes = 65536.0;
    compute_pacer_params(rtc, NULL, &max_burst_bytes);

    uint64_t now_ms = tailrtc_now_ms();
    uint64_t rtx_pkts = 0;
    uint64_t rtx_bytes = 0;
    _Alignas(4) uint8_t rtx_buf[TAILRTC_SLAB_SLOT_SIZE];

    for (size_t i = 0; i < seq_count; i++) {
        uint16_t orig_seq = seqs[i];
        tailrtc_rtp_hist_entry_t *entry = &rtc->rtp_history[orig_seq & TAILRTC_HISTORY_MASK];
        if (!entry->valid || entry->seq != orig_seq) {
            continue;
        }
        /* Ignore stale packets (> 2000 ms old) or recently retransmitted (< 20 ms).
         * Keep the RTX window wide enough to outlast transient congestion queue drains
         * (e.g. 20 -> 2 Mbps step-downs) so receivers don't stall waiting for a PLI timeout. */
        if (now_ms < entry->send_ms || (now_ms - entry->send_ms) > 2000ULL) {
            continue;
        }
        if (entry->last_rtx_ms > 0 && now_ms >= entry->last_rtx_ms &&
            (now_ms - entry->last_rtx_ms) < 20ULL) {
            continue;
        }

        int has_twcc = (entry->twcc_offset >= 16u &&
                        (size_t)entry->twcc_offset + 2u <= entry->hdr_len);
        uint16_t cand_twcc_seq = rtc->twcc_seq;
        uint16_t cand_rtx_seq = rtc->rtx_seq;

        int pkt_len = tailrtc_rtp_build_rtx_packet(
            entry->data,
            entry->hdr_len,
            entry->payload_len,
            rtc->offer.rtx_pt,
            rtc->rtx_ssrc,
            cand_rtx_seq,
            entry->twcc_offset,
            has_twcc ? cand_twcc_seq : 0u,
            rtx_buf,
            TAILRTC_SLAB_SLOT_SIZE - 32u);

        if (pkt_len <= 0) {
            continue;
        }

        if (tailrtc_srtp_protect_rtp(srtp, rtx_buf, &pkt_len, (int)sizeof(rtx_buf)) != 0 ||
            pkt_len <= 0) {
            continue;
        }
        /* Advance rtx_seq immediately once tailrtc_srtp_protect_rtp records (rtx_ssrc, cand_rtx_seq)
         * so a transient sendto() failure cannot permanently wedge RTX with replay_fail. */
        rtc->rtx_seq = (uint16_t)(cand_rtx_seq + 1u);

        ssize_t sent = tailrtc_sendto(rtc->sock, rtx_buf, (size_t)pkt_len, 0,
                              (const struct sockaddr *)&rtc->remote_addr,
                              rtc->remote_addr_len);
        if (sent > 0) {
            if (has_twcc) {
                rtc->twcc_seq = (uint16_t)(cand_twcc_seq + 1u);
                tailrtc_bwe_on_packet_sent(&rtc->bwe, cand_twcc_seq, (int64_t)tailrtc_now_us(), (uint16_t)sent, 1);
            }
            rtc->pacer_tokens_bytes -= (double)sent;
            double rtx_floor = -max_burst_bytes * 0.25;
            if (rtx_floor < -4096.0) rtx_floor = -4096.0;
            if (rtc->pacer_tokens_bytes < rtx_floor) {
                rtc->pacer_tokens_bytes = rtx_floor;
            }
            entry->last_rtx_ms = now_ms;
            rtx_pkts++;
            rtx_bytes += (uint64_t)sent;
            if (rtx_pkts >= 24u) {
                break;
            }
        }
    }

    if (rtx_pkts > 0) {
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->retransmitted_packets_sent += rtx_pkts;
        rtc->retransmitted_bytes_sent += rtx_bytes;
        rtc->packets_sent += rtx_pkts;
        rtc->bytes_sent += rtx_bytes;
        tailrtc_mutex_unlock(&rtc->stats_lock);
    }
}

void tailrtc_handle_rtcp_packet(tailrtc_t *rtc, uint8_t *rx_buf, size_t len)
{
    int rtcp_len = (int)len;
    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    int urc = srtp ? tailrtc_srtp_unprotect_rtcp(srtp, rx_buf, &rtcp_len) : -1;
    if (urc == 0) {
        tailrtc_rtcp_events_t ev;
        tailrtc_rtcp_parse_compound(rx_buf, (size_t)rtcp_len,
                                    rtc->video_ssrc, tailrtc_now_unix_us(),
                                    &rtc->fir_state, &ev);
        if (ev.got_rr || ev.got_pli || ev.got_fir || ev.got_nack) {
            tailrtc_mutex_lock(&rtc->stats_lock);
            if (ev.got_rr) {
                rtc->rtcp_rr_received++;
                if (ev.rtt_ms > 0.0) {
                    rtc->rtt_ms = ev.rtt_ms;
                    rtc->io_rtt_ms = ev.rtt_ms;
                }
            }
            if (ev.got_pli) rtc->pli_count++;
            if (ev.got_fir) rtc->fir_count++;
            if (ev.got_nack) rtc->nack_count++;
            tailrtc_mutex_unlock(&rtc->stats_lock);
        }
        if (ev.got_nack && ev.nack_seq_count > 0) {
            handle_nack_retransmissions(rtc, ev.nack_seqs, ev.nack_seq_count);
        }
        if (ev.got_twcc && ev.twcc_pkt && ev.twcc_len >= 20u) {
            uint32_t new_bps = 0;
            int notify = tailrtc_bwe_on_twcc_feedback(
                &rtc->bwe, ev.twcc_pkt, ev.twcc_len,
                (int64_t)tailrtc_now_us(), &new_bps);
            if (notify >= 0) {
                tailrtc_mutex_lock(&rtc->stats_lock);
                rtc->available_outgoing_bitrate_bps = rtc->bwe.target_bps;
                rtc->target_bitrate_bps = rtc->bwe.target_bps;
                tailrtc_mutex_unlock(&rtc->stats_lock);
            }
            if (notify > 0) {
                tailrtc_fire_target_bitrate(rtc, new_bps);
            }
        }
        if (ev.got_pli || ev.got_fir) {
            tailrtc_fire_request_keyframe(rtc);
        }
    }
}

/* Priority audio drain: runs on io_thread BEFORE video pacer so 20 ms Opus packets
 * are never delayed behind video bursts. Zero malloc. */
void tailrtc_drain_audio_ring(tailrtc_t *rtc)
{
    uint32_t tail = atomic_load_explicit(&rtc->audio_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&rtc->audio_head, memory_order_acquire);
    if (tail == head) {
        return;
    }

    if (!rtc->has_remote_addr || !atomic_load_explicit(&rtc->connected, memory_order_acquire)) {
        atomic_store_explicit(&rtc->audio_tail, head, memory_order_release);
        return;
    }

    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return;
    }

    uint8_t apt = atomic_load_explicit(&rtc->audio_pt, memory_order_acquire);
    if (apt == 0u) {
        atomic_store_explicit(&rtc->audio_tail, head, memory_order_release);
        return;
    }
    rtc->audio_rtp_sender.pt = apt;

    _Alignas(4) uint8_t pkt[TAILRTC_AUDIO_SLOT_MAX + 32u];
    uint64_t sent_pkts = 0;
    uint64_t sent_bytes = 0;
    uint64_t now_ms = tailrtc_now_ms();

    while (tail != head) {
        const tailrtc_audio_slot_t *slot = &rtc->audio_ring[tail & TAILRTC_AUDIO_RING_MASK];
        uint16_t pay_len = slot->len;
        uint32_t rtp_ts = slot->rtp_ts;
        if (pay_len > 0 && pay_len <= TAILRTC_AUDIO_SLOT_MAX - 32u) {
            int marker = (rtc->audio_rtp_sender.packets_sent == 0u) ? 1 : 0;
            uint16_t seq = rtc->audio_rtp_sender.seq++;
            pkt[0] = 0x80u; /* V=2, P=0, X=0, CC=0 */
            pkt[1] = (uint8_t)((marker ? 0x80u : 0x00u) | (apt & 0x7Fu));
            pkt[2] = (uint8_t)((seq >> 8) & 0xFFu);
            pkt[3] = (uint8_t)(seq & 0xFFu);
            pkt[4] = (uint8_t)((rtp_ts >> 24) & 0xFFu);
            pkt[5] = (uint8_t)((rtp_ts >> 16) & 0xFFu);
            pkt[6] = (uint8_t)((rtp_ts >> 8) & 0xFFu);
            pkt[7] = (uint8_t)(rtp_ts & 0xFFu);
            pkt[8] = (uint8_t)((rtc->audio_ssrc >> 24) & 0xFFu);
            pkt[9] = (uint8_t)((rtc->audio_ssrc >> 16) & 0xFFu);
            pkt[10] = (uint8_t)((rtc->audio_ssrc >> 8) & 0xFFu);
            pkt[11] = (uint8_t)(rtc->audio_ssrc & 0xFFu);
            memcpy(pkt + 12u, slot->data, pay_len);

            int pkt_len = (int)(12u + pay_len);
            if (tailrtc_srtp_protect_rtp(srtp, pkt, &pkt_len, (int)sizeof(pkt)) == 0 && pkt_len > 0) {
                ssize_t sent = tailrtc_sendto(rtc->sock, pkt, (size_t)pkt_len, 0,
                                      (const struct sockaddr *)&rtc->remote_addr,
                                      rtc->remote_addr_len);
                if (sent > 0) {
                    rtc->audio_rtp_sender.packets_sent++;
                    rtc->audio_rtp_sender.octets_sent += (uint32_t)pay_len;
                    rtc->audio_rtp_sender.last_rtp_ts = rtp_ts;
                    rtc->audio_rtp_sender.last_rtp_mono_ms = now_ms;
                    sent_pkts++;
                    sent_bytes += (uint64_t)sent;
                }
            }
        }
        tail++;
        atomic_store_explicit(&rtc->audio_tail, tail, memory_order_release);
    }

    if (sent_pkts > 0) {
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->audio_packets_sent += sent_pkts;
        rtc->audio_bytes_sent += sent_bytes;
        tailrtc_mutex_unlock(&rtc->stats_lock);
    }
}

static uint32_t rtp_header_ts(const uint8_t *hdr)
{
    return ((uint32_t)hdr[4] << 24) |
           ((uint32_t)hdr[5] << 16) |
           ((uint32_t)hdr[6] << 8)  |
           (uint32_t)hdr[7];
}

/* Returns:
 *   0 if slab is drained (or not connected)
 *   1 if backpressured with EAGAIN/EWOULDBLOCK (caller should enable POLLOUT)
 *   2 if backpressured with ENOBUFS (caller should use short poll backoff)
 *   3 if paced by token bucket (caller should use short poll backoff)
 */
int tailrtc_drain_tx_slab(tailrtc_t *rtc)
{
    uint32_t idx = 0;
    tailrtc_slab_slot_t *slot = NULL;

    if (atomic_exchange_explicit(&rtc->limits_dirty, 0, memory_order_acq_rel)) {
        uint32_t min_bps = atomic_load_explicit(&rtc->desired_min_bps, memory_order_acquire);
        uint32_t max_bps = atomic_load_explicit(&rtc->desired_max_bps, memory_order_acquire);
        uint32_t prev_target = rtc->bwe.target_bps;
        tailrtc_bwe_set_limits(&rtc->bwe, min_bps, max_bps);
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->available_outgoing_bitrate_bps = rtc->bwe.target_bps;
        rtc->target_bitrate_bps = rtc->bwe.target_bps;
        tailrtc_mutex_unlock(&rtc->stats_lock);
        if (rtc->bwe.target_bps != prev_target) {
            rtc->bwe.last_notified_bps = rtc->bwe.target_bps;
            rtc->bwe.last_notify_us = (int64_t)tailrtc_now_us();
            tailrtc_fire_target_bitrate(rtc, rtc->bwe.target_bps);
        }
    }

    rtc->pacer_next_wait_us = 0;

    if (!rtc->has_remote_addr || !atomic_load_explicit(&rtc->connected, memory_order_acquire)) {
        while (tailrtc_slab_peek_slot(&rtc->tx_slab, &idx) != NULL) {
            tailrtc_slab_release_read(&rtc->tx_slab, idx);
        }
        rtc->has_protected_slot = 0;
        rtc->tx_mid_frame = 0;
        return 0;
    }

    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return 0;
    }

    /* Token-bucket pacer refill: pace regular video at max(2.5 * target_bps, 2.5 Mbps) */
    double pacing_bps = 2500000.0;
    double max_burst_bytes = 65536.0;
    compute_pacer_params(rtc, &pacing_bps, &max_burst_bytes);
    int in_overuse = (rtc->bwe.bw_state == TAILRTC_BW_OVERUSE || rtc->bwe.rate_state == 2);
    int clean_lan = (!rtc->bwe.had_overuse && !in_overuse && rtc->io_rtt_ms < 15.0);

    uint64_t now_us = tailrtc_now_us();
    if (rtc->pacer_last_us == 0) {
        rtc->pacer_last_us = now_us;
        rtc->pacer_tokens_bytes = max_burst_bytes;
    }
    uint64_t dt_us = (now_us > rtc->pacer_last_us) ? (now_us - rtc->pacer_last_us) : 0ULL;
    if (dt_us > 50000ULL) {
        dt_us = 50000ULL;
    }
    rtc->pacer_last_us = now_us;

    rtc->pacer_tokens_bytes += (pacing_bps / 8.0) * ((double)dt_us / 1e6);
    if (rtc->pacer_tokens_bytes > max_burst_bytes) {
        rtc->pacer_tokens_bytes = max_burst_bytes;
    }

    int backpressure = 0;
    int request_keyframe = 0;
    uint64_t sent_pkts = 0;
    uint64_t sent_bytes = 0;

    while ((slot = tailrtc_slab_peek_slot(&rtc->tx_slab, &idx)) != NULL) {
        if (rtc->pacer_tokens_bytes < 0.0) {
            uint64_t now_ms = tailrtc_now_ms();
            const uint64_t stale_ms = 1000ULL;
            if (now_ms > slot->enqueue_ms && (now_ms - slot->enqueue_ms) > stale_ms) {
                /* Pacer backlog grew truly stale (>1s): flush the entire slab and reset
                 * pacer tokens so the freshly requested IDR is not trapped behind
                 * broken P-frames. */
                uint64_t dropped = 0;
                do {
                    tailrtc_slab_release_read(&rtc->tx_slab, idx);
                    rtc->has_protected_slot = 0;
                    dropped++;
                } while ((slot = tailrtc_slab_peek_slot(&rtc->tx_slab, &idx)) != NULL);
                rtc->tx_mid_frame = 0;
                rtc->pacer_tokens_bytes = max_burst_bytes;
                atomic_fetch_add_explicit(&rtc->tx_slab.drops, dropped, memory_order_relaxed);
                request_keyframe = 1;
                break;
            }
            if (rtc->tx_mid_frame &&
                (slot->len < 12u || rtp_header_ts(slot->data) != rtc->tx_mid_frame_ts)) {
                rtc->tx_mid_frame = 0;
            }
            if (!(clean_lan && rtc->tx_mid_frame)) {
                double deficit_bytes = -rtc->pacer_tokens_bytes;
                double bytes_per_us = (pacing_bps / 8.0) / 1e6;
                uint64_t wait_us = (bytes_per_us > 0.0)
                    ? ((uint64_t)(deficit_bytes / bytes_per_us) + 1ULL)
                    : 1000ULL;
                if (wait_us < 50ULL) {
                    wait_us = 50ULL;
                } else if (wait_us > 15000ULL) {
                    wait_us = 15000ULL;
                }
                rtc->pacer_next_wait_us = wait_us;
                backpressure = 3;
                break;
            }
        }

        if (!rtc->has_protected_slot || rtc->protected_slot_idx != idx) {
            uint16_t raw_len = slot->len;
            uint8_t hdr_len = slot->hdr_len;
            uint8_t twcc_off = slot->twcc_offset;

            if (raw_len < 12u || raw_len > TAILRTC_SLAB_SLOT_SIZE - 32u) {
                rtc->tx_mid_frame = 0;
                atomic_fetch_add_explicit(&rtc->tx_slab.drops, 1u, memory_order_relaxed);
                tailrtc_slab_release_read(&rtc->tx_slab, idx);
                continue;
            }

            /* Save unencrypted RTP packet in history ring for NACK/RTX */
            uint16_t seq = (uint16_t)(((uint16_t)slot->data[2] << 8) | slot->data[3]);
            tailrtc_rtp_hist_entry_t *hist = &rtc->rtp_history[seq & TAILRTC_HISTORY_MASK];
            hist->seq = seq;
            hist->hdr_len = hdr_len >= 12u ? hdr_len : 12u;
            hist->payload_len = raw_len >= hist->hdr_len ? (uint16_t)(raw_len - hist->hdr_len) : 0u;
            hist->twcc_offset = twcc_off;
            hist->send_ms = tailrtc_now_ms();
            hist->last_rtx_ms = 0;
            memcpy(hist->data, slot->data, raw_len);
            hist->valid = 1u;

            /* Stamp candidate wire-order TWCC sequence number before SRTP protect */
            int has_twcc = (twcc_off >= 16u && (size_t)twcc_off + 2u <= raw_len);
            uint16_t cand_twcc_seq = rtc->twcc_seq;
            if (has_twcc) {
                slot->data[twcc_off] = (uint8_t)((cand_twcc_seq >> 8) & 0xFFu);
                slot->data[twcc_off + 1u] = (uint8_t)(cand_twcc_seq & 0xFFu);
            }

            int len_io = (int)raw_len;
            int prc = tailrtc_srtp_protect_rtp(srtp, slot->data, &len_io, (int)TAILRTC_SLAB_SLOT_SIZE);
            if (prc != 0 || len_io <= 0 || len_io > (int)TAILRTC_SLAB_SLOT_SIZE) {
                rtc->tx_mid_frame = 0;
                atomic_fetch_add_explicit(&rtc->tx_slab.drops, 1u, memory_order_relaxed);
                tailrtc_slab_release_read(&rtc->tx_slab, idx);
                continue;
            }
            if (has_twcc) {
                rtc->twcc_seq = (uint16_t)(cand_twcc_seq + 1u);
                rtc->protected_slot_has_twcc = 1;
                rtc->protected_slot_twcc_seq = cand_twcc_seq;
            } else {
                rtc->protected_slot_has_twcc = 0;
            }
            slot->len = (uint16_t)len_io;
            rtc->has_protected_slot = 1;
            rtc->protected_slot_idx = idx;
        }

        ssize_t sent = tailrtc_sendto(rtc->sock, slot->data, (size_t)slot->len, 0,
                                      (const struct sockaddr *)&rtc->remote_addr,
                                      rtc->remote_addr_len);
        if (sent < 0) {
#if defined(_WIN32)
            int err = WSAGetLastError();
            if (err == WSAEINTR) {
                continue;
            }
            if (err == WSAEWOULDBLOCK || err == WSAENOBUFS) {
                int is_nobufs = (err == WSAENOBUFS);
#else
            int err = errno;
            if (err == EINTR) {
                continue;
            }
            if (err == EAGAIN || err == EWOULDBLOCK || err == ENOBUFS) {
                int is_nobufs = (err == ENOBUFS);
#endif
                uint64_t now_ms = tailrtc_now_ms();
                if (rtc->socket_stall_since_ms == 0) {
                    rtc->socket_stall_since_ms = now_ms;
                }
                if (now_ms > rtc->socket_stall_since_ms && (now_ms - rtc->socket_stall_since_ms) > 150ULL) {
                    uint64_t dropped = 0;
                    do {
                        tailrtc_slab_release_read(&rtc->tx_slab, idx);
                        rtc->has_protected_slot = 0;
                        dropped++;
                    } while ((slot = tailrtc_slab_peek_slot(&rtc->tx_slab, &idx)) != NULL &&
                             now_ms > slot->enqueue_ms && (now_ms - slot->enqueue_ms) > 150ULL);
                    rtc->socket_stall_since_ms = 0;
                    rtc->tx_mid_frame = 0;
                    atomic_fetch_add_explicit(&rtc->tx_slab.drops, dropped, memory_order_relaxed);
                    request_keyframe = 1;
                    continue;
                }
                backpressure = is_nobufs ? 2 : 1;
                break;
            }
            rtc->tx_mid_frame = 0;
            atomic_fetch_add_explicit(&rtc->tx_slab.drops, 1u, memory_order_relaxed);
            rtc->has_protected_slot = 0;
            tailrtc_slab_release_read(&rtc->tx_slab, idx);
            continue;
        }
        rtc->socket_stall_since_ms = 0;

        if (rtc->protected_slot_has_twcc) {
            tailrtc_bwe_on_packet_sent(&rtc->bwe,
                                       rtc->protected_slot_twcc_seq,
                                       (int64_t)tailrtc_now_us(),
                                       (uint16_t)sent,
                                       0);
        }
        /* RFC 3711 leaves the 12-byte RTP header unencrypted; M=1 marks frame end. */
        if ((slot->data[1] & 0x80u) == 0u) {
            rtc->tx_mid_frame = 1;
            rtc->tx_mid_frame_ts = rtp_header_ts(slot->data);
        } else {
            rtc->tx_mid_frame = 0;
        }
        rtc->pacer_tokens_bytes -= (double)sent;
        if (rtc->pacer_tokens_bytes < -max_burst_bytes) {
            rtc->pacer_tokens_bytes = -max_burst_bytes;
        }
        rtc->has_protected_slot = 0;
        sent_pkts++;
        sent_bytes += (uint64_t)sent;
        tailrtc_slab_release_read(&rtc->tx_slab, idx);
    }

    if (sent_pkts > 0) {
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->packets_sent += sent_pkts;
        rtc->bytes_sent += sent_bytes;
        tailrtc_mutex_unlock(&rtc->stats_lock);
    }

    if (request_keyframe) {
        tailrtc_fire_request_keyframe(rtc);
    }

    return backpressure;
}

int tailrtc_send_audio_packet(tailrtc_t *rtc,
                              const uint8_t *opus_data,
                              size_t len,
                              uint32_t rtp_ts_48khz)
{
    if (!rtc || !opus_data || len == 0 || len > TAILRTC_AUDIO_SLOT_MAX - 32u) {
        return -1;
    }
    if (!atomic_load_explicit(&rtc->connected, memory_order_acquire) ||
        !atomic_load_explicit(&rtc->audio_enabled, memory_order_acquire)) {
        return 0;
    }

    tailrtc_mutex_lock(&rtc->audio_lock);
    uint32_t head = atomic_load_explicit(&rtc->audio_head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&rtc->audio_tail, memory_order_acquire);
    if ((head - tail) >= TAILRTC_AUDIO_RING_SLOTS) {
        tailrtc_mutex_unlock(&rtc->audio_lock);
        return -2;
    }
    tailrtc_audio_slot_t *slot = &rtc->audio_ring[head & TAILRTC_AUDIO_RING_MASK];
    memcpy(slot->data, opus_data, len);
    slot->len = (uint16_t)len;
    slot->rtp_ts = rtp_ts_48khz;
    atomic_store_explicit(&rtc->audio_head, head + 1u, memory_order_release);
    tailrtc_mutex_unlock(&rtc->audio_lock);

    tailrtc_wake_io_thread(rtc);
    return 0;
}

typedef struct slab_emit_ctx_s {
    tailrtc_t *rtc;
    uint32_t cur_idx;
    uint8_t hdr_len;
    uint8_t twcc_offset;
    uint64_t enqueue_ms;
    uint64_t pkts_added;
    int emit_failed;
} slab_emit_ctx_t;

static uint8_t *slab_acquire_cb(void *vctx, size_t *out_cap)
{
    slab_emit_ctx_t *ctx = (slab_emit_ctx_t *)vctx;
    uint8_t *buf = tailrtc_slab_acquire_write(&ctx->rtc->tx_slab, &ctx->cur_idx);
    if (!buf) {
        ctx->emit_failed = 1;
        *out_cap = 0;
        return NULL;
    }
    *out_cap = TAILRTC_SLAB_SLOT_SIZE - 32u; /* leave headroom for SRTP auth tag */
    return buf;
}

static int slab_commit_cb(void *vctx, size_t pkt_len)
{
    slab_emit_ctx_t *ctx = (slab_emit_ctx_t *)vctx;
    if (pkt_len == 0 || pkt_len > TAILRTC_SLAB_SLOT_SIZE - 32u) {
        ctx->emit_failed = 1;
        return -1;
    }

    tailrtc_slab_commit_write_ex(
        &ctx->rtc->tx_slab,
        ctx->cur_idx,
        (uint16_t)pkt_len,
        ctx->hdr_len,
        ctx->twcc_offset,
        ctx->enqueue_ms);
    ctx->pkts_added++;
    if (ctx->pkts_added == 1u || (ctx->pkts_added & 31u) == 0u) {
        tailrtc_wake_io_thread(ctx->rtc);
    }
    return 0;
}

int tailrtc_send_video_frame_ex(tailrtc_t *rtc, const tailrtc_video_frame_t *frame)
{
    if (!rtc || !frame || !frame->data || frame->len == 0) {
        return -1;
    }
    if (!atomic_load_explicit(&rtc->connected, memory_order_acquire) ||
        !atomic_load_explicit(&rtc->video_enabled, memory_order_acquire)) {
        return 0;
    }
    if (!atomic_load_explicit(&rtc->srtp, memory_order_acquire)) {
        return 0;
    }

    slab_emit_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rtc = rtc;
    ctx.enqueue_ms = tailrtc_now_ms();

    tailrtc_mutex_lock(&rtc->send_lock);
    ctx.hdr_len = (uint8_t)tailrtc_rtp_sender_header_len(&rtc->rtp_sender);
    ctx.twcc_offset = tailrtc_rtp_sender_twcc_offset(&rtc->rtp_sender);

    int pkts;
    if (frame->codec == TAILRTC_CODEC_H265) {
        pkts = tailrtc_h265_packetize_frame(
            &rtc->rtp_sender,
            frame->data, frame->len,
            frame->is_avcc,
            frame->rtp_timestamp_90khz,
            frame->is_keyframe,
            frame->vps, frame->vps_len,
            frame->sps, frame->sps_len,
            frame->pps, frame->pps_len,
            slab_acquire_cb,
            slab_commit_cb,
            &ctx);
    } else {
        pkts = tailrtc_h264_packetize_frame(
            &rtc->rtp_sender,
            frame->data, frame->len,
            frame->is_avcc,
            frame->rtp_timestamp_90khz,
            frame->is_keyframe,
            frame->sps, frame->sps_len,
            frame->pps, frame->pps_len,
            slab_acquire_cb,
            slab_commit_cb,
            &ctx);
    }
    if (pkts > 0) {
        rtc->rtp_sender.last_rtp_mono_ms = ctx.enqueue_ms;
    }
    tailrtc_mutex_unlock(&rtc->send_lock);

    if (ctx.pkts_added > 0) {
        if (pkts > 0) {
            tailrtc_mutex_lock(&rtc->stats_lock);
            rtc->frames_sent++;
            if (frame->is_keyframe) {
                rtc->keyframes_sent++;
            }
            tailrtc_mutex_unlock(&rtc->stats_lock);
        }
        tailrtc_wake_io_thread(rtc);
    }

    if (pkts < 0 && ctx.emit_failed) {
        tailrtc_fire_request_keyframe(rtc);
    }

    return pkts;
}

int tailrtc_send_video_frame(tailrtc_t *rtc,
                             const uint8_t *frame_data,
                             size_t len,
                             int is_avcc,
                             uint32_t rtp_timestamp_90khz,
                             int is_keyframe,
                             const uint8_t *sps,
                             size_t sps_len,
                             const uint8_t *pps,
                             size_t pps_len)
{
    tailrtc_video_frame_t f;
    memset(&f, 0, sizeof(f));
    f.codec = TAILRTC_CODEC_H264;
    f.data = frame_data;
    f.len = len;
    f.is_avcc = is_avcc;
    f.rtp_timestamp_90khz = rtp_timestamp_90khz;
    f.is_keyframe = is_keyframe;
    f.sps = sps;
    f.sps_len = sps_len;
    f.pps = pps;
    f.pps_len = pps_len;
    return tailrtc_send_video_frame_ex(rtc, &f);
}
