/* The game's movies (Bink 1), decoded with FFmpeg. Contributed by DannyDLux90. Only built when build_ffmpeg.sh
 * has made the libraries; without them the game skips its movies, as it does when a movie file is missing. */
#ifdef MOVIES
#include "guest.h"
#include "movie.h"
#include "input.h"
#include <stdlib.h>
#include <strings.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>

/* 44.1 kHz Bink audio leads the video by about 0.8 seconds. Use the existing
 * 48 kHz stereo output. The audio thread owns read_pos while playing. */
enum { RATE = 48000, RING = 131072, W = 640, H = 480 };
static int16_t pcm[RING][2];
static unsigned read_pos, write_pos, active, consumers;
#define LOAD(p) __atomic_load_n(&(p), __ATOMIC_SEQ_CST)
#define STORE(p,v) __atomic_store_n(&(p),(v),__ATOMIC_SEQ_CST)
int movie_mix(int16_t *out, unsigned frames) {
    if (!LOAD(active)) return 0;
    __atomic_add_fetch(&consumers,1,__ATOMIC_SEQ_CST);
    if (!LOAD(active)) { __atomic_sub_fetch(&consumers,1,__ATOMIC_SEQ_CST); return 0; }
    unsigned r=LOAD(read_pos), w=LOAD(write_pos), n=w-r;
    if (n>frames) n=frames;
    for (unsigned i=0;i<n;++i) memcpy(out+2*i,pcm[(r+i)%RING],4);
    memset(out+2*n,0,4*(frames-n));
    STORE(read_pos,r+n);
    __atomic_sub_fetch(&consumers,1,__ATOMIC_SEQ_CST);
    return 1;
}

typedef struct {
    FILE *file;
    AVIOContext *io;
    AVFormatContext *fmt;
    AVCodecContext *video,*audio;
    AVPacket *pkt;
    AVFrame *frame;
    SwrContext *swr;
    struct SwsContext *scale;
    uint8_t *rgba;
    int16_t samples[8192][2];
    unsigned last_buttons, frames, shown, count, fps, den;
    int silent;
    uint64_t start;
} Movie;

static int read_file(void *p,uint8_t *dst,int n) {
    int got=(int)fread(dst,1,n,p);
    return got?got:(ferror((FILE*)p)?AVERROR(EIO):AVERROR_EOF);
}
static int64_t seek_file(void *p,int64_t off,int whence) {
    FILE *f=p;
    if (whence==AVSEEK_SIZE) {
        long pos=ftell(f);
        if (pos<0 || fseek(f,0,SEEK_END)) return -1;
        long len=ftell(f);
        return fseek(f,pos,SEEK_SET)?-1:len;
    }
    return fseek(f,(long)off,whence & ~AVSEEK_FORCE)?-1:ftell(f);
}
static AVCodecContext *codec(AVStream *s) {
    const AVCodec *dec=avcodec_find_decoder(s->codecpar->codec_id);
    if (!dec) return NULL;
    AVCodecContext *c=avcodec_alloc_context3(dec);
    if (!c) return NULL;
    c->thread_count=1; c->thread_type=0; c->max_pixels=W*H;
    if (avcodec_parameters_to_context(c,s->codecpar)<0 || avcodec_open2(c,dec,NULL)<0)
        avcodec_free_context(&c);
    return c;
}
static int movie_open(Movie *m,const char *path) {
    uint32_t h[11];
    m->file=fopen(path,"rb");
    if (!m->file || fread(h,1,sizeof h,m->file)!=sizeof h || memcmp(h,"BIKi",4) ||
        h[5]!=W || h[6]!=H || !h[2] || h[2]>100000 || !h[7] || h[7]>60000 ||
        !h[8] || h[8]>1001 || h[10]!=1 || seek_file(m->file,0,AVSEEK_SIZE)!=(int64_t)h[1]+8 ||
        fseek(m->file,0,SEEK_SET)) return 0;
    m->count=h[2]; m->fps=h[7]; m->den=h[8];
    m->fmt=avformat_alloc_context(); m->pkt=av_packet_alloc(); m->frame=av_frame_alloc();
    m->rgba=av_malloc(W*H*4);
    if (!m->fmt || !m->pkt || !m->frame || !m->rgba) return 0;
    uint8_t *buf=av_malloc(65536);
    if (!buf) return 0;
    m->io=avio_alloc_context(buf,65536,0,m->file,read_file,NULL,seek_file);
    if (!m->io) {av_free(buf);return 0;}
    m->fmt->pb=m->io; m->fmt->flags|=AVFMT_FLAG_CUSTOM_IO;
    const AVInputFormat *bink=av_find_input_format("bink");
    if (!bink || avformat_open_input(&m->fmt,NULL,bink,NULL)<0 || m->fmt->nb_streams!=2 ||
        m->fmt->streams[0]->codecpar->codec_id!=AV_CODEC_ID_BINKVIDEO ||
        m->fmt->streams[1]->codecpar->codec_id!=AV_CODEC_ID_BINKAUDIO_RDFT) return 0;
    m->video=codec(m->fmt->streams[0]); m->audio=codec(m->fmt->streams[1]);
    return m->video && m->audio;
}
static int push_audio(Movie *m) {
    if (m->silent) return 1;
    AVFrame *f=m->frame;
    if (!m->swr) {
        AVChannelLayout out=AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&m->swr,&out,AV_SAMPLE_FMT_S16,RATE,&f->ch_layout,
              f->format,f->sample_rate,0,NULL)<0 || swr_init(m->swr)<0) return 0;
    }
    uint8_t *dst=(uint8_t*)m->samples;
    int n=swr_convert(m->swr,&dst,8192,(const uint8_t**)f->extended_data,f->nb_samples);
    if (n<0) return 0;
    unsigned w=LOAD(write_pos);
    if (w-LOAD(read_pos)+(unsigned)n>RING) {
        STORE(active,0);
        m->silent=1;
        plat_log("Bink audio not draining, continuing with monotonic clock");
        return 1;
    }
    for(int i=0;i<n;i++) memcpy(pcm[(w+i)%RING],m->samples[i],4);
    STORE(write_pos,w+n);
    return 1;
}
static unsigned buttons(void) {
    Pad p={0}; plat_pad(&p);
    return p.buttons & (PAD_TRIANGLE|PAD_START);
}
static int skip(Movie *m) {
    unsigned now=buttons(), pressed=now & ~m->last_buttons;
    m->last_buttons=now;
    return pressed!=0;
}
static uint64_t elapsed(Movie *m) {
    uint64_t wall=plat_us()-m->start;
    uint64_t sound=(uint64_t)LOAD(read_pos)*1000000/RATE;
    /* Fall back to the monotonic timer if the console's audio port is unavailable. */
    if (m->silent || wall>sound+150000) return wall;
    /* The output thread consumes blocks of 1024 samples. Avoid quantising
       presentation times to 21 ms while staying within one block of audio. */
    return wall<sound+22000 ? wall : sound+22000;
}
static int wait_for(Movie *m,uint64_t pts) {
    while (elapsed(m)<pts) {
        if (skip(m)) return 0;
        plat_sleep_ms(2);
    }
    return !skip(m);
}
static int show(Movie *m) {
    AVFrame *f=m->frame;
    if (f->width!=W || f->height!=H || m->frames>=m->count) return -1;
    uint64_t pts=(uint64_t)m->frames*1000000*m->den/m->fps;
    ++m->frames;
    if (m->start && elapsed(m)>pts+1000000ull*m->den/m->fps && m->frames%5) return skip(m)?0:1;
    m->scale=sws_getCachedContext(m->scale,W,H,f->format,W,H,AV_PIX_FMT_RGBA,
                                  SWS_FAST_BILINEAR,NULL,NULL,NULL);
    uint8_t *dst[]={m->rgba,NULL,NULL,NULL}; int stride[]={W*4,0,0,0};
    /* the answer is the number of lines, or 0 from FFmpeg's own code for this processor */
    if (!m->scale || sws_scale(m->scale,(const uint8_t*const*)f->data,f->linesize,0,H,dst,stride)<0) return -1;
    if (!m->start) {m->start=plat_us(); STORE(active,!m->silent);}
    if (!wait_for(m,pts)) return 0;
    movie_present(m->rgba); ++m->shown;
    return 1;
}
static int play(Movie *m) {
    m->last_buttons=buttons();
    int r;
    while ((r=av_read_frame(m->fmt,m->pkt))>=0) {
        int audio=m->pkt->stream_index==1;
        AVCodecContext *c=audio?m->audio:m->video;
        r=avcodec_send_packet(c,m->pkt);
        av_packet_unref(m->pkt);
        if (r<0) return -1;
        while ((r=avcodec_receive_frame(c,m->frame))>=0) {
            int ok=audio?(push_audio(m)?1:-1):show(m);
            av_frame_unref(m->frame);
            if (ok<=0) return ok;
        }
        if (r!=AVERROR(EAGAIN) && r!=AVERROR_EOF) return -1;
    }
    if (r!=AVERROR_EOF || m->frames!=m->count) return -1;
    return wait_for(m,(uint64_t)m->frames*1000000*m->den/m->fps);
}
/* what FFmpeg has to say goes to our log */
static void say(void *ctx,int level,const char *fmt,va_list args) {
    char line[256];
    (void)ctx;
    if (level>AV_LOG_ERROR) return;
    vsnprintf(line,sizeof line,fmt,args);
    line[strcspn(line,"\n")]=0;
    plat_log("FFmpeg: %s",line);
}
int movie_play(const char *name) {
    char path[512];
    const char *leaf=name;
    for(const char *s=name;*s;s++) if (*s=='/' || *s=='\\') leaf=s+1;
    const char *files[]={"vlogo.bik","eaxlogo.bik","geeks.bik",NULL};
    unsigned i=0;
    while(files[i] && strcasecmp(leaf,files[i])) ++i;
    if (!files[i]) return -1;
    snprintf(path,sizeof path,"%s/data/movies/%s",g_game_dir,files[i]);
    Movie *m=calloc(1,sizeof *m);
    if (!m) return -1;
    int result=-1;
    av_log_set_callback(say);
    STORE(read_pos,0); STORE(write_pos,0);
    plat_log("Bink open %s",path);
    if (movie_open(m,path) && movie_begin()) {
        movie_sound_start();
        result=play(m);
        STORE(active,0);
        while(LOAD(consumers)) plat_sleep_ms(1);
        movie_end();
    }
    plat_log("Bink %s: %s, decoded %u/%u, presented %u, audio %u stereo frames",
             files[i],result<0?"error":result?"complete":"skipped",m->frames,m->count,m->shown,LOAD(write_pos));
    sws_freeContext(m->scale); swr_free(&m->swr);
    avcodec_free_context(&m->video); avcodec_free_context(&m->audio);
    av_packet_free(&m->pkt); av_frame_free(&m->frame);
    avformat_close_input(&m->fmt);
    if(m->io)av_freep(&m->io->buffer);
    avio_context_free(&m->io);
    av_free(m->rgba);
    if(m->file)fclose(m->file);
    free(m);
    return result;
}
#endif
