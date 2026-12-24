/*
 * Switch build of libavcodec/wmaprodec.c plus a cheap stream reset for the
 * "xmaframes" decoder.
 *
 * The raw-frame XMA decoder has no flush callback, so every guest context
 * clear used to free the codec and open a new one (avcodec_open2: MDCT
 * tables, VLC tables, float DSP). In the city profile (sd_logs31) that was
 * ~9 % of the audio thread, which itself used a full core. All of that setup
 * depends only on the stream format, so for an unchanged format the reset
 * below restores exactly the post-init decode state instead.
 */
#include <stddef.h>
#include <string.h>
#include "libavcodec/wmaprodec.c"

int rex_xmaframes_reset(AVCodecContext *avctx)
{
    WMAProDecodeCtx *s;
    int8_t nb_channels;
    int i;

    if (!avctx || !avctx->priv_data || !avctx->codec ||
        avctx->codec->id != AV_CODEC_ID_XMAFRAMES)
        return AVERROR(EINVAL);
    s = avctx->priv_data;
    nb_channels = s->nb_channels;
    if (nb_channels <= 0 || nb_channels > WMAPRO_MAX_CHANNELS)
        return AVERROR(EINVAL);

    /* Everything from the packet decode state on is per-stream state. The
     * format tables, MDCT contexts and windows before it are untouched.
     * decode_init leaves this region zeroed (priv_data is av_mallocz'd)
     * except for the fields restored below. */
    memset(&s->pgb, 0, sizeof(*s) - offsetof(WMAProDecodeCtx, pgb));
    s->nb_channels = nb_channels;
    s->skip_frame  = 0;  /* decode_init: codec_id != AV_CODEC_ID_WMAPRO */
    s->packet_loss = 1;
    for (i = 0; i < nb_channels; i++)
        s->channel[i].prev_block_len = s->samples_per_frame;

    memset(s->frame_data, 0, sizeof(s->frame_data));
    init_put_bits(&s->pb, s->frame_data, MAX_FRAMESIZE);
    return 0;
}
