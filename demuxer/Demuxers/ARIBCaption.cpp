// SPDX-License-Identifier: GPL-2.0-or-later
#include "stdafx.h"
#include "LAVFDemuxer.h"
#include "ARIBCaption.h"

namespace
{
constexpr int64_t MiB = 1024 * 1024;

// Keep playback's AVIO position, demuxer/parser state and queued A/V packets intact.
// The interrupt callback also bounds av_read_frame when the selected PID goes silent.
struct CaptionProbe
{
    AVFormatContext *ctx = avformat_alloc_context();
    AVIOInterruptCB parent;
    ULONGLONG deadline;
    int64_t limit;

    CaptionProbe(AVIOInterruptCB interrupt, bool metadata)
        : parent(interrupt), deadline(GetTickCount64() + (metadata ? 250 : 1000)), limit((metadata ? 32 : 384) * MiB)
    {
    }

    ~CaptionProbe() { avformat_close_input(&ctx); }

    static int Interrupted(void *opaque)
    {
        auto &probe = *static_cast<CaptionProbe *>(opaque);
        return GetTickCount64() >= probe.deadline ||
               (probe.ctx && probe.ctx->pb && probe.ctx->pb->bytes_read >= probe.limit) ||
               (probe.parent.callback && probe.parent.callback(probe.parent.opaque));
    }

    bool Open(const char *url, int pid)
    {
        const AVInputFormat *format = av_find_input_format("mpegts");
        if (!ctx || !url || !*url || !format)
            return false;
        ctx->flags |= AVFMT_FLAG_NOPARSE | AVFMT_FLAG_NOFILLIN;
        ctx->interrupt_callback = {Interrupted, this};
        ctx->probesize = MiB;
        AVDictionary *options = nullptr;
        int ret = av_dict_set(&options, "protocol_whitelist", "file", 0);
        if (ret >= 0)
            ret = avformat_open_input(&ctx, url, format, &options);
        av_dict_free(&options);
        if (ret < 0)
            return false;
        for (unsigned i = 0; i < ctx->nb_streams; ++i)
            if (ctx->streams[i]->id != pid)
                ctx->streams[i]->discard = AVDISCARD_ALL;
        return true;
    }
};
} // namespace

void CLAVFDemuxer::FlushARIB()
{
    m_aribPreroll.clear();
    m_rtARIBPrerollEnd = Packet::INVALID_TIME;
}

void CLAVFDemuxer::ProbeARIB(AVStream *stream, REFERENCE_TIME target)
{
    if (!m_bMPEGTS || !m_bLocalFile || m_pBluRay || !m_avFormat->pb ||
        !(m_avFormat->pb->seekable & AVIO_SEEKABLE_NORMAL) || (m_avFormat->flags & AVFMT_FLAG_NETWORK))
        return;

    const bool metadata = target == Packet::INVALID_TIME;
    const int64_t position = metadata ? 0 : avio_tell(m_avFormat->pb);
    if (position < 0)
        return;

    CaptionProbe probe(m_avFormat->interrupt_callback, metadata);
    if (!probe.Open(m_avFormat->url, stream->id))
        return;

    // MPEG-TS uses a wrapping 90 kHz clock. The byte position is only a search hint.
    const int64_t targetPTS = ConvertRTToTimestamp(target, 1, 90000);
    auto copyPacket = [stream](const AVPacket &src, REFERENCE_TIME time) {
        auto packet = std::make_unique<Packet>();
        if (packet->SetData(src.data, src.size) < 0)
            return std::unique_ptr<Packet>();
        packet->StreamId = stream->index;
        packet->bSyncPoint = TRUE;
        packet->rtPTS = packet->rtStart = time;
        packet->rtStop = time + 1;
        return packet;
    };

    // Start small for dialogue. Music cues may span several minutes with only
    // repeated management groups in between. Do not infer an end from those.
    constexpr int maxWindow = 320;
    for (int window : {8, 48, maxWindow})
    {
        const int64_t start = std::max<int64_t>(0, position - window * MiB);
        if (!metadata && av_seek_frame(probe.ctx, -1, start, AVSEEK_FLAG_BYTE) < 0)
            return;

        std::unique_ptr<Packet> management, statement;
        ARIB::PacketInfo current;
        bool resolved = false;
        bool reached = false;
        AVPacket pkt{};
        while (!CaptionProbe::Interrupted(&probe))
        {
            av_packet_unref(&pkt);
            const int ret = av_read_frame(probe.ctx, &pkt);
            if (ret < 0)
            {
                reached = ret == AVERROR_EOF;
                break;
            }
            if (probe.ctx->streams[pkt.stream_index]->id != stream->id)
                continue;
            if (!metadata && pkt.pts == AV_NOPTS_VALUE)
                continue;

            const int64_t delta = metadata ? 0 : av_compare_mod(pkt.pts, targetPTS, 1ULL << 33);
            if (delta > 0)
            {
                reached = true;
                break;
            }

            ARIB::PacketInfo info;
            if ((pkt.flags & AV_PKT_FLAG_CORRUPT) || !ARIB::Parse(pkt.data, pkt.size, info))
            {
                // An unknown update may have replaced the last caption. Leave it to
                // the native decoder and never replay an older statement over it.
                statement.reset();
                resolved = false;
                continue;
            }
            if (info.management)
            {
                if (metadata)
                {
                    av_dict_set(&stream->metadata, "language", info.language, 0);
                    break;
                }
                if (management && (info.groupB != current.groupB || info.languageTag != current.languageTag ||
                                   strcmp(info.language, current.language)))
                {
                    statement.reset();
                    resolved = true;
                }
                current = info;
                management = copyPacket(pkt, target);
            }
            else if (management && info.groupB == current.groupB && info.languageTag == current.languageTag &&
                     (info.text || info.clear))
            {
                resolved = true;
                const int64_t elapsed = -delta / 90; // 90 kHz ticks to milliseconds
                const int64_t remaining = info.durationMs - elapsed;
                if (info.durationMs >= 0 && remaining <= 0)
                {
                    statement.reset();
                    continue;
                }
                // One DirectShow tick separates management and statement at segment start.
                statement = copyPacket(pkt, target + 1);
                if (statement && info.durationMs >= 0 && elapsed > 0 &&
                    !ARIB::RetargetTime(statement->GetData(), statement->GetDataSize(), remaining))
                    statement.reset();
            }
        }
        av_packet_unref(&pkt);
        if (metadata || !reached || CaptionProbe::Interrupted(&probe))
            return;

        if (management && (resolved || start == 0 || window == maxWindow))
        {
            m_aribPreroll.push_back(std::move(management));
            if (statement)
                m_aribPreroll.push_back(std::move(statement));
            if (resolved)
                m_rtARIBPrerollEnd = target;
            return;
        }
        if (!start)
            break;
    }
}
