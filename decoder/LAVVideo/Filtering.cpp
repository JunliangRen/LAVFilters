/*
 *      Copyright (C) 2010-2021 Hendrik Leppkes
 *      http://www.1f0.de
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "stdafx.h"
#include "LAVVideo.h"

static void lav_free_lavframe(void *opaque, uint8_t *data)
{
    LAVFrame *frame = (LAVFrame *)opaque;
    FreeLAVFrameBuffers(frame);
    SAFE_CO_FREE(opaque);
}

static void lav_unref_frame(void *opaque, uint8_t *data)
{
    AVBufferRef *buf = (AVBufferRef *)opaque;
    av_buffer_unref(&buf);
}

static void avfilter_free_lav_buffer(LAVFrame *pFrame)
{
    av_frame_free((AVFrame **)&pFrame->priv_data);
}

void CLAVVideo::ResetFilterGraph()
{
    avfilter_graph_free(&m_pFilterGraph);
    m_pFilterBufferSrc = nullptr;
    m_pFilterBufferSink = nullptr;
    m_filterPixFmt = LAVPixFmt_None;
    m_filterWidth = m_filterHeight = 0;
    m_filterBpp = 0;
    m_filterDeintMode = SWDeintMode_None;
    m_filterDeintOutput = DeintOutput_FramePerField;
    m_filterPending = {};
}

HRESULT CLAVVideo::Filter(LAVFrame *pFrame, bool estimatedStop)
{
    if (!pFrame)
    {
        ResetFilterGraph();
        return E_OUTOFMEMORY;
    }

    int ret = 0;
    BOOL bFlush = pFrame->flags & LAV_FRAME_FLAG_FLUSH;
    const auto deintMode = (LAVSWDeintModes)m_settings.SWDeintMode;
    const auto deintOutput = (LAVDeintOutput)m_settings.SWDeintOutput;

    // A queued graph belongs to its saved input and cadence, even when the
    // decoder or current settings now bypass software processing.
    if ((bFlush && m_pFilterGraph) ||
        (!bFlush && m_Decoder.IsInterlaced(FALSE) && m_settings.DeintMode != DeintMode_Disable &&
         deintMode != SWDeintMode_None &&
         (pFrame->format == LAVPixFmt_YUV420 || pFrame->format == LAVPixFmt_YUV422 ||
          pFrame->format == LAVPixFmt_NV12 || pFrame->format == LAVPixFmt_YUV422bX)))
    {
        AVPixelFormat ff_pixfmt = bFlush ? AV_PIX_FMT_NONE : getFFPixelFormatFromLAV(pFrame->format, pFrame->bpp);

        if (!bFlush && (!m_pFilterGraph || pFrame->format != m_filterPixFmt || pFrame->bpp != m_filterBpp ||
                        pFrame->width != m_filterWidth || pFrame->height != m_filterHeight ||
                        deintMode != m_filterDeintMode || deintOutput != m_filterDeintOutput))
        {
            // Deliver delayed frames with the old configuration before reconfiguring the graph.
            if (m_pFilterGraph)
            {
                HRESULT hr = Filter(GetFlushFrame());
                if (FAILED(hr))
                {
                    ReleaseFrame(&pFrame);
                    return hr;
                }
            }

            DbgLog((LOG_TRACE, 10, L":Filter()(init) Initializing software deinterlacing filter..."));
            m_filterPixFmt = pFrame->format;
            m_filterBpp = pFrame->bpp;
            m_filterWidth = pFrame->width;
            m_filterHeight = pFrame->height;
            m_filterDeintMode = deintMode;
            m_filterDeintOutput = deintOutput;

            char args[512];

            const AVFilter *buffersrc = avfilter_get_by_name("buffer");
            const AVFilter *buffersink = avfilter_get_by_name("buffersink");
            m_pFilterGraph = avfilter_graph_alloc();
            if (!m_pFilterGraph || !buffersrc || !buffersink || ff_pixfmt == AV_PIX_FMT_NONE)
            {
                ResetFilterGraph();
                goto deliver;
            }

            av_opt_set(m_pFilterGraph, "thread_type", "slice", AV_OPT_SEARCH_CHILDREN);
            av_opt_set_int(m_pFilterGraph, "threads", FFMAX(1, av_cpu_count() / 2), AV_OPT_SEARCH_CHILDREN);

            // 0/0 is not a valid value for avfilter, make sure it doesn't happen
            AVRational aspect_ratio = pFrame->aspect_ratio;
            if (aspect_ratio.num == 0 || aspect_ratio.den == 0)
                aspect_ratio = {0, 1};

            _snprintf_s(args, sizeof(args), "video_size=%dx%d:pix_fmt=%s:time_base=1/10000000:pixel_aspect=%d/%d",
                        pFrame->width, pFrame->height, av_get_pix_fmt_name(ff_pixfmt), aspect_ratio.num,
                        aspect_ratio.den);
            ret = avfilter_graph_create_filter(&m_pFilterBufferSrc, buffersrc, "in", args, nullptr, m_pFilterGraph);
            if (ret < 0)
            {
                DbgLog((LOG_TRACE, 10, L"::Filter()(init) Creating the input buffer filter failed with code %d", ret));
                ResetFilterGraph();
                goto deliver;
            }

            _snprintf_s(args, sizeof(args), "pixel_formats=%s",
                        (ff_pixfmt == AV_PIX_FMT_NV12) ? "nv12,yuv420p" : av_get_pix_fmt_name(ff_pixfmt));
            ret = avfilter_graph_create_filter(&m_pFilterBufferSink, buffersink, "out", args, nullptr, m_pFilterGraph);
            if (ret < 0)
            {
                DbgLog((LOG_TRACE, 10, L"::Filter()(init) Creating the buffer sink filter failed with code %d", ret));
                ResetFilterGraph();
                goto deliver;
            }

            /* Endpoints for the filter graph. */
            AVFilterInOut *outputs = avfilter_inout_alloc();
            AVFilterInOut *inputs = avfilter_inout_alloc();
            if (!outputs || !inputs || !(outputs->name = av_strdup("in")) || !(inputs->name = av_strdup("out")))
            {
                avfilter_inout_free(&outputs);
                avfilter_inout_free(&inputs);
                ResetFilterGraph();
                goto deliver;
            }
            outputs->filter_ctx = m_pFilterBufferSrc;
            outputs->pad_idx = 0;
            outputs->next = nullptr;

            inputs->filter_ctx = m_pFilterBufferSink;
            inputs->pad_idx = 0;
            inputs->next = nullptr;

            if (m_filterDeintMode == SWDeintMode_YADIF)
                _snprintf_s(args, sizeof(args), "yadif=mode=%s:parity=auto:deint=interlaced",
                            (m_filterDeintOutput == DeintOutput_FramePerField) ? "send_field" : "send_frame");
            else if (m_filterDeintMode == SWDeintMode_W3FDIF_Simple)
                _snprintf_s(args, sizeof(args), "w3fdif=filter=simple:deint=interlaced:mode=%s:parity=auto",
                            (m_filterDeintOutput == DeintOutput_FramePerField) ? "field" : "frame");
            else if (m_filterDeintMode == SWDeintMode_W3FDIF_Complex)
                _snprintf_s(args, sizeof(args), "w3fdif=filter=complex:deint=interlaced:mode=%s:parity=auto",
                            (m_filterDeintOutput == DeintOutput_FramePerField) ? "field" : "frame");
            else if (m_filterDeintMode == SWDeintMode_BWDIF)
                _snprintf_s(args, sizeof(args), "bwdif=mode=%s:parity=auto:deint=interlaced",
                            (m_filterDeintOutput == DeintOutput_FramePerField) ? "send_field" : "send_frame");
            else
                ASSERT(0);

            ret = avfilter_graph_parse_ptr(m_pFilterGraph, args, &inputs, &outputs, nullptr);
            avfilter_inout_free(&inputs);
            avfilter_inout_free(&outputs);
            if (ret < 0)
            {
                DbgLog((LOG_TRACE, 10, L"::Filter()(init) Parsing the graph failed with code %d", ret));
                ResetFilterGraph();
                goto deliver;
            }

            if ((ret = avfilter_graph_config(m_pFilterGraph, nullptr)) < 0)
            {
                DbgLog((LOG_TRACE, 10, L"::Filter()(init) Configuring the graph failed with code %d", ret));
                ResetFilterGraph();
                goto deliver;
            }

            DbgLog((LOG_TRACE, 10, L":Filter()(init) avfilter Initialization complete"));
        }

        if (!m_pFilterGraph)
            goto deliver;

        if (pFrame->direct)
        {
            HRESULT hr = DeDirectFrame(pFrame, true);
            if (FAILED(hr))
            {
                ReleaseFrame(&pFrame);
                return hr;
            }
        }

        FilterPicture picture = m_filterPending;
        AVFrame *in_frame = nullptr;
        BOOL refcountedFrame = (m_Decoder.HasThreadSafeBuffers() == S_OK);
        // When flushing, we feed a NULL frame
        if (!bFlush)
        {
            in_frame = av_frame_alloc();
            if (!in_frame)
            {
                ReleaseFrame(&pFrame);
                ResetFilterGraph();
                return E_OUTOFMEMORY;
            }

            for (int i = 0; i < 4; i++)
            {
                in_frame->data[i] = pFrame->data[i];
                in_frame->linesize[i] = (int)pFrame->stride[i];
            }

            in_frame->width = pFrame->width;
            in_frame->height = pFrame->height;
            in_frame->format = ff_pixfmt;
            in_frame->pts = pFrame->rtStart;
            in_frame->flags |= pFrame->interlaced ? AV_FRAME_FLAG_INTERLACED : 0;
            in_frame->flags |= pFrame->tff ? AV_FRAME_FLAG_TOP_FIELD_FIRST : 0;
            in_frame->sample_aspect_ratio = pFrame->aspect_ratio;

            if (refcountedFrame)
            {
                AVBufferRef *pFrameBuf = av_buffer_create(nullptr, 0, lav_free_lavframe, pFrame, 0);
                if (!pFrameBuf)
                {
                    av_frame_free(&in_frame);
                    ReleaseFrame(&pFrame);
                    ResetFilterGraph();
                    return E_OUTOFMEMORY;
                }
                const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((AVPixelFormat)in_frame->format);
                int planes = (in_frame->format == AV_PIX_FMT_NV12) ? 2 : desc->nb_components;

                for (int i = 0; i < planes; i++)
                {
                    int h_shift = (i == 1 || i == 2) ? desc->log2_chroma_h : 0;
                    int plane_size = (in_frame->height >> h_shift) * in_frame->linesize[i];

                    AVBufferRef *planeRef = av_buffer_ref(pFrameBuf);
                    if (planeRef)
                        in_frame->buf[i] = av_buffer_create(in_frame->data[i], plane_size, lav_unref_frame, planeRef,
                                                            AV_BUFFER_FLAG_READONLY);
                    if (!in_frame->buf[i])
                    {
                        // The shared buffer owns pFrame, including on partial setup.
                        av_buffer_unref(&planeRef);
                        av_buffer_unref(&pFrameBuf);
                        av_frame_free(&in_frame);
                        ResetFilterGraph();
                        return E_OUTOFMEMORY;
                    }
                }
                av_buffer_unref(&pFrameBuf);
            }

            // For inferred durations, prefer the next presentation timestamp.
            // A large timestamp jump should not extend a picture across a gap.
            if (picture.estimatedStop && pFrame->rtStart > picture.start &&
                pFrame->rtStart - picture.start <= REF_SECOND_MULT)
                picture.stop = pFrame->rtStart;

            m_filterPending = {pFrame->rtStart, pFrame->rtStop, pFrame->avgFrameDuration, pFrame->ext_format,
                               pFrame->flags, pFrame->interlaced != 0, estimatedStop};
            if (estimatedStop && pFrame->durationHint > 1 && pFrame->durationHint <= REF_SECOND_MULT &&
                pFrame->rtStart <= INT64_MAX - pFrame->durationHint)
                m_filterPending.stop = pFrame->rtStart + pFrame->durationHint;
        }
        else if (picture.start == AV_NOPTS_VALUE)
        {
            ReleaseFrame(&pFrame);
            ResetFilterGraph();
            return S_OK;
        }

        if ((ret = av_buffersrc_write_frame(m_pFilterBufferSrc, in_frame)) < 0)
        {
            DbgLog((LOG_TRACE, 10, L"::Filter(): Sending the frame to the filter failed with code %d", ret));
            av_frame_free(&in_frame);
            if (bFlush || !refcountedFrame)
                ReleaseFrame(&pFrame);
            ResetFilterGraph();
            return E_FAIL;
        }

        const BOOL bFramePerField = (m_filterDeintOutput == DeintOutput_FramePerField);

        AVFrame *out_frame = av_frame_alloc();
        HRESULT hrDeliver = out_frame ? S_OK : E_OUTOFMEMORY;
        bool secondField = false;
        while (SUCCEEDED(hrDeliver) && ((ret = av_buffersink_get_frame(m_pFilterBufferSink, out_frame)) >= 0))
        {
            LAVFrame *outFrame = nullptr;
            hrDeliver = AllocateFrame(&outFrame);
            if (FAILED(hrDeliver))
                break;
            outFrame->priv_data = av_frame_alloc();
            if (!outFrame->priv_data)
            {
                ReleaseFrame(&outFrame);
                hrDeliver = E_OUTOFMEMORY;
                break;
            }

            // Copy most settings over
            AVPixelFormatMapping map = getFFToLAVPixFmtMapping((AVPixelFormat)out_frame->format);
            ASSERT(map.conversion == false);
            outFrame->format = map.lavpixfmt;
            outFrame->bpp = m_filterBpp;
            outFrame->sw_format = outFrame->format;
            outFrame->ext_format = picture.format;
            outFrame->avgFrameDuration = picture.avgDuration;
            outFrame->flags = picture.flags;

            outFrame->width = out_frame->width;
            outFrame->height = out_frame->height;
            outFrame->aspect_ratio = out_frame->sample_aspect_ratio;
            outFrame->tff = !!(out_frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST);

            // The graph emits the previous picture, including at EOF. Split
            // that picture's own interval at a shared boundary. Progressive
            // pictures pass through once even in double-rate mode.
            outFrame->rtStart = picture.start;
            outFrame->rtStop = picture.stop;
            if (bFramePerField)
            {
                if (picture.interlaced)
                {
                    const REFERENCE_TIME midpoint = picture.stop - (picture.stop - picture.start) / 2;
                    if (secondField)
                        outFrame->rtStart = midpoint;
                    else
                        outFrame->rtStop = midpoint;
                    secondField = true;
                }
                // Keep the negotiated rate stable across mixed content.
                if (outFrame->avgFrameDuration != AV_NOPTS_VALUE)
                    outFrame->avgFrameDuration /= 2;
            }

            for (int i = 0; i < 4; i++)
            {
                outFrame->data[i] = out_frame->data[i];
                outFrame->stride[i] = out_frame->linesize[i];
            }

            outFrame->destruct = avfilter_free_lav_buffer;
            av_frame_move_ref((AVFrame *)outFrame->priv_data, out_frame);

            hrDeliver = DeliverToRenderer(outFrame);
        }
        if (SUCCEEDED(hrDeliver) && ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
            hrDeliver = E_FAIL;
        if (bFlush || !refcountedFrame)
            ReleaseFrame(&pFrame);
        av_frame_free(&in_frame);
        av_frame_free(&out_frame);

        // Never let a rejected field carry over into a later input.
        if (bFlush || FAILED(hrDeliver))
            ResetFilterGraph();

        return hrDeliver;
    }
    else
    {
        if (bFlush)
        {
            ReleaseFrame(&pFrame);
            return S_OK;
        }
        if (m_pFilterGraph)
        {
            HRESULT hr = Filter(GetFlushFrame());
            if (FAILED(hr))
            {
                ReleaseFrame(&pFrame);
                return hr;
            }
        }
        m_filterPixFmt = LAVPixFmt_None;
    deliver:
        return DeliverToRenderer(pFrame);
    }
}
