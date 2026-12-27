/*
 * msi_tcp_native 0.2.0 - experimental libmirisdr-6 -> rtl_tcp bridge
 * Copyright (c) 2026. GPL-2.0-or-later.
 * Based on no copied third-party source; uses libmirisdr-6 public C API.
 *
 * Built for one MSI2500/MSI001 SDR per process, local WebSDR client.
 * Hardware: ISOC, ZERO IF, 504_S8, 2048000 complex IQ samples/s.
 * TCP: RTL0 header, rtl_tcp 5-byte control frames, unsigned interleaved IQ8.
 * Output: 512000 or 1024000 complex samples/s after 63-tap FIR.
 * Hardware tested with three MSI.SDR units and WebSDR classic; long-term stability unverified.
 */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <mirisdr.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define INPUT_RATE 2048000U
#define DEFAULT_RATE 1024000U
#define TAPS 63
#define SLOTS 256
#define TX_BATCH 32768
#define SLOT_BYTES 32768
#define MAX_OUTPUT (SLOT_BYTES/2)

static volatile sig_atomic_t stopping;
static void on_signal(int sig) { (void)sig; stopping=1; }

typedef struct { unsigned char bytes[SLOT_BYTES]; size_t len; } slot_t;
typedef struct {
    slot_t slots[SLOTS];
    unsigned head, tail, used;
    pthread_mutex_t lock;
    int notifyfd;
    uint64_t callback_bytes, queue_dropped_bytes, callback_count, usb_lost, usb_gaps;
    mirisdr_dev_t *dev;
} capture_t;

typedef struct {
    int index, port, gain_db, sock, notifyfd, bandwidth;
    uint32_t frequency, output_rate;
    unsigned decim, phase, hpos;
    float taps[TAPS], ih[2*TAPS], qh[2*TAPS];
    capture_t capture;
    pthread_t usb_thread;
    int usb_started;
    uint64_t sent_bytes;
} server_t;

static void reset_dsp(server_t *s) {
    const double fc = s->decim==4 ? 0.105 : 0.225;
    double sum=0;
    for(unsigned i=0;i<TAPS;i++) {
        int n=(int)i-(TAPS-1)/2;
        double sinc = n==0 ? 2*fc : sin(2*M_PI*fc*n)/(M_PI*n);
        double window=0.54-0.46*cos(2*M_PI*i/(TAPS-1));
        s->taps[i]=(float)(sinc*window);
        sum+=s->taps[i];
    }
    for(unsigned i=0;i<TAPS;i++) s->taps[i]/=(float)sum;
    memset(s->ih,0,sizeof s->ih);
    memset(s->qh,0,sizeof s->qh);
    s->phase=s->hpos=0;
}
static void clear_queue(capture_t *c) {
    pthread_mutex_lock(&c->lock);
    c->head=c->tail=c->used=0;
    pthread_mutex_unlock(&c->lock);
}
static uint8_t to_u8(float x) {
    int v=(int)lrintf(x)+128;
    return (uint8_t)(v<0 ? 0 : v>255 ? 255 : v);
}
/* Mirrored circular delay line: contiguous FIR history, no modulus in taps loop. */
static size_t process_iq(server_t *s, const unsigned char *in, size_t n, unsigned char *out) {
    size_t used=0;
    unsigned pos=s->hpos, phase=s->phase;
    unsigned decim=s->decim;
    for(size_t i=0;i+1<n;i+=2) {
        float iv=(float)(int8_t)in[i], qv=(float)(int8_t)in[i+1];
        s->ih[pos]=s->ih[pos+TAPS]=iv;
        s->qh[pos]=s->qh[pos+TAPS]=qv;
        ++pos;
        if(pos==TAPS) pos=0;
        if(phase==0) {
            const float *pi=s->ih+pos+TAPS-1;
            const float *pq=s->qh+pos+TAPS-1;
            float a=0,b=0;
            for(unsigned t=0;t<TAPS;++t) {
                float h=s->taps[t];
                a+=h*pi[-(int)t];
                b+=h*pq[-(int)t];
            }
            out[used++]=to_u8(a);
            out[used++]=to_u8(b);
        }
        ++phase;
        if(phase==decim)phase=0;
    }
    s->hpos=pos;s->phase=phase;
    return used;
}
/* Runs from the USB read thread. Keep this short: no TCP or DSP here. */
static void mirisdr_callback(unsigned char *buf, uint32_t len, void *ctx) {
    capture_t *c=(capture_t *)ctx;
    mirisdr_buffer_info_t bi;
    int have_info=(mirisdr_get_buffer_info(c->dev,&bi)==0);
    size_t at=0;
    uint64_t notify=1;
    pthread_mutex_lock(&c->lock);
    c->callback_count++;
    c->callback_bytes+=len;
    if(c->callback_count==1) fprintf(stderr,"[native] PRIMEIRO BUFFER USB recebido: %u bytes\n",len);
    if(have_info) {c->usb_lost+=bi.gap_samples;c->usb_gaps+=bi.gaps_len;}
    while(at<len) {
        size_t n=len-at;
        if(n>SLOT_BYTES) n=SLOT_BYTES;
        n &= ~(size_t)1; /* Preserve signed I/Q byte pairs. */
        if(!n) break;
        if(c->used==SLOTS) {
            c->queue_dropped_bytes += (uint64_t)(len-at);
            break;
        }
        slot_t *sl=&c->slots[c->tail];
        memcpy(sl->bytes,buf+at,n);
        sl->len=n;
        c->tail=(c->tail+1)%SLOTS;
        c->used++;
        at+=n;
    }
    pthread_mutex_unlock(&c->lock);
    (void)write(c->notifyfd,&notify,sizeof notify);
}
static void *usb_main(void *arg) {
    capture_t *c=(capture_t *)arg;
    int result=mirisdr_read_async(c->dev,mirisdr_callback,c,0,0);
    fprintf(stderr,"[native] leitura USB encerrada: %d, callbacks=%llu, bytes_USB=%llu\n",result,(unsigned long long)c->callback_count,(unsigned long long)c->callback_bytes);
    uint64_t one=1; (void)write(c->notifyfd,&one,sizeof one);
    return NULL;
}
static int send_all(int fd,const uint8_t *buf,size_t n) {
    while(n && !stopping) {
        ssize_t k=send(fd,buf,n,MSG_NOSIGNAL|MSG_DONTWAIT);
        if(k>0) {buf+=k;n-=(size_t)k;continue;}
        if(k<0 && errno==EINTR) continue;
        if(k<0 && (errno==EAGAIN||errno==EWOULDBLOCK)) {
            struct pollfd p={.fd=fd,.events=POLLOUT};
            int r=poll(&p,1,1000);
            if(r>0 && (p.revents&POLLOUT)) continue;
            if(r==0) continue; /* TCP backpressure is not a fatal error */
            fprintf(stderr,"[native] TX poll: revents=%hd erro=%d\n",p.revents,errno);
        }
        fprintf(stderr,"[native] TX send falhou: errno=%d (%s)\n",errno,strerror(errno));
        return -1;
    }
    return n ? -1 : 0;
}
static int make_listener(int port) {
    int fd=socket(AF_INET,SOCK_STREAM,0);
    if(fd<0)return -1;
    int yes=1; (void)setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof yes);
    struct sockaddr_in a={0};
    a.sin_family=AF_INET;
    a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    a.sin_port=htons((uint16_t)port);
    if(bind(fd,(struct sockaddr *)&a,sizeof a)<0 || listen(fd,1)<0) {
        perror("bind/listen"); close(fd); return -1;
    }
    return fd;
}
static int open_receiver(server_t *s) {
    capture_t *c=&s->capture;
    int r=mirisdr_open(&c->dev,(uint32_t)s->index);
    if(r<0) { fprintf(stderr,"[native] falha mirisdr_open: %d\n",r);return -1; }
    /* These settings reproduce the known-working miri_sdr setup. */
    if(mirisdr_set_hw_flavour(c->dev,MIRISDR_HW_DEFAULT)<0 ||
       mirisdr_set_transfer(c->dev,"ISOC")<0 ||
       mirisdr_set_sample_format(c->dev,"504_S8")<0 ||
       mirisdr_set_sample_rate(c->dev,INPUT_RATE)<0 ||
       mirisdr_set_if_freq(c->dev,0)<0 ||
       mirisdr_set_bandwidth(c->dev,(uint32_t)s->bandwidth)<0 ||
       mirisdr_set_center_freq(c->dev,s->frequency)<0 ||
       mirisdr_set_tuner_gain(c->dev,s->gain_db)<0) {
        fprintf(stderr,"[native] alguma configuracao do MSI.SDR foi recusada\n");
        mirisdr_close(c->dev);c->dev=NULL;return -1;
    }
    fprintf(stderr,"[native] receptor=%d freq=%u Hz gain=%d dB filtro=%d Hz entrada=%u S/s\n",
            s->index,mirisdr_get_center_freq(c->dev),mirisdr_get_tuner_gain(c->dev),
            s->bandwidth,mirisdr_get_sample_rate(c->dev));
    if(mirisdr_get_sample_rate(c->dev)!=INPUT_RATE) {
        fprintf(stderr,"[native] ERRO: sample rate real inesperada\n");
        mirisdr_close(c->dev);c->dev=NULL;return -1;
    }
    if(mirisdr_reset_buffer(c->dev)<0) {
        fprintf(stderr,"[native] aviso: nao foi possivel resetar buffers\n");
    }
    if(pthread_create(&s->usb_thread,NULL,usb_main,c)!=0) {
        perror("pthread_create"); mirisdr_close(c->dev);c->dev=NULL;return -1;
    }
    s->usb_started=1;
    return 0;
}
static void close_receiver(server_t *s) {
    capture_t *c=&s->capture;
    if(s->usb_started) {
        (void)mirisdr_cancel_async(c->dev);
        pthread_join(s->usb_thread,NULL);
        s->usb_started=0;
    }
    if(c->dev) {mirisdr_close(c->dev);c->dev=NULL;}
    clear_queue(c);
}
static int handle_cmd(server_t *s,const uint8_t cmd[5]) {
    uint32_t nw;
    memcpy(&nw,cmd+1,4);
    uint32_t val=ntohl(nw);
    capture_t *c=&s->capture;
    switch(cmd[0]) {
    case 0x01: /* tune */
        if(val>=100000 && val<=2000000000U && val!=s->frequency) {
            int r=mirisdr_set_center_freq(c->dev,val);
            if(r<0) {fprintf(stderr,"[native] sintonia rejeitada: %u\n",val);return -1;}
            s->frequency=val;clear_queue(c);reset_dsp(s);
            fprintf(stderr,"[native] sintonia: %u Hz\n",mirisdr_get_center_freq(c->dev));
        }
        break;
    case 0x02: /* rtl_tcp sample rate */
        if(val!=512000 && val!=1024000) {
            fprintf(stderr,"[native] taxa TCP nao suportada: %u\n",val);
            return -1;
        }
        if(val!=s->output_rate) {
            s->output_rate=val;s->decim=INPUT_RATE/val;
            clear_queue(c); reset_dsp(s);
            fprintf(stderr,"[native] TCP %u S/s, decimacao %u:1\n",val,s->decim);
        }
        break;
    case 0x03: /* AGC not supported */
        if(val) fprintf(stderr,"[native] AGC solicitado, mas nao implementado; mantendo ganho fixo\n");
        break;
    case 0x04: /* conventional rtl_tcp gain: 0.1 dB */
        /* Leave fixed gain alone by default, to match existing WebSDR behavior. */
        break;
    default: break;
    }
    return 0;
}
static int serve(server_t *s,int fd) {
    static const unsigned char header[12]={'R','T','L','0',0,0,0,0,0,0,0,0};
    capture_t *c=&s->capture;
    s->decim=INPUT_RATE/s->output_rate;s->sent_bytes=0;
    c->callback_bytes=c->queue_dropped_bytes=c->callback_count=c->usb_lost=c->usb_gaps=0;
    reset_dsp(s);
    if(open_receiver(s)<0)return -1;
    if(send_all(fd,header,sizeof header)<0)goto done;
    fprintf(stderr,"[native] cabecalho RTL0 enviado; aguardando comandos e amostras\n");
    uint8_t out[MAX_OUTPUT],iq[SLOT_BYTES],ctrl[5],tx[TX_BATCH];
    size_t txlen=0;
    int first_iq=1;
    size_t ctrl_len=0;
    time_t last_report=time(NULL);
    while(!stopping) {
        struct pollfd p[2]={{.fd=fd,.events=POLLIN},{.fd=s->notifyfd,.events=POLLIN}};
        int n=poll(p,2,250);
        if(n<0) {if(errno==EINTR)continue;perror("poll");break;}
        if(p[0].revents&(POLLHUP|POLLERR|POLLNVAL)) {
            fprintf(stderr,"[native] TCP desligado: revents=0x%x\n",p[0].revents); break;
        }
        if(p[0].revents&POLLIN) {
            uint8_t bytes[512]; ssize_t got=recv(fd,bytes,sizeof bytes,MSG_DONTWAIT);
            if(got==0) {fprintf(stderr,"[native] WebSDR fechou o TCP (recv=0)\n");break;}
            if(got<0 && errno!=EINTR && errno!=EAGAIN) {fprintf(stderr,"[native] recv erro=%d\n",errno);break;}
            for(ssize_t i=0;i<got;i++) {
                ctrl[ctrl_len++]=bytes[i];
                if(ctrl_len==5) {
                    ctrl_len=0;
                    if(handle_cmd(s,ctrl)<0)goto done;
                }
            }
        }
        if(p[1].revents&POLLIN) {
            uint64_t count;
            while(read(s->notifyfd,&count,sizeof count)>0){}
        }
        /* Drain several USB buffers per turn; batch small IQ chunks into TCP writes.
           Keep each pass bounded so tuning/control remains responsive. */
        for(unsigned batch=0;batch<64;++batch) {
            size_t len=0;
            pthread_mutex_lock(&c->lock);
            if(c->used) {
                slot_t *sl=&c->slots[c->head];
                len=sl->len;
                memcpy(iq,sl->bytes,len);
                c->head=(c->head+1)%SLOTS;
                c->used--;
            }
            pthread_mutex_unlock(&c->lock);
            if(!len) break;
            size_t amount=process_iq(s,iq,len,out);
            if(first_iq && amount) {
                fprintf(stderr,"[native] PRIMEIRO BLOCO IQ gerado: %zu bytes\n",amount);
                first_iq=0;
            }
            if(amount>TX_BATCH-txlen) {
                if(send_all(fd,tx,txlen)<0)goto done;
                s->sent_bytes+=txlen;
                txlen=0;
            }
            memcpy(tx+txlen,out,amount);
            txlen+=amount;
            if(txlen>=16384) {
                if(send_all(fd,tx,txlen)<0)goto done;
                s->sent_bytes+=txlen;
                txlen=0;
            }
        }
        /* Flush partial batch when no USB backlog remains. */
        pthread_mutex_lock(&c->lock);
        unsigned pending=c->used;
        pthread_mutex_unlock(&c->lock);
        if(txlen && !pending) {
            if(send_all(fd,tx,txlen)<0)goto done;
            s->sent_bytes+=txlen;
            txlen=0;
        }
        time_t now=time(NULL);
        if(now-last_report>=10) {
            mirisdr_stream_stats_t st={0};
            int ok=mirisdr_get_stream_stats(c->dev,&st);
            pthread_mutex_lock(&c->lock);
            uint64_t qlost=c->queue_dropped_bytes;
            unsigned queued=c->used;
            pthread_mutex_unlock(&c->lock);
            fprintf(stderr,"[native] TX=%.1f MiB USB=%.1f MiB callbacks=%llu queue=%u/%u drops_queue=%llu B usb_lost=%llu samples%s\n",
                s->sent_bytes/1048576.0,c->callback_bytes/1048576.0,(unsigned long long)c->callback_count,queued,SLOTS,
                (unsigned long long)qlost,
                (unsigned long long)(ok==0?st.lost:c->usb_lost),ok==0?"":" (callback)");
            last_report=now;
        }
    }
done:
    close_receiver(s);
    return 0;
}
static void usage(const char *p) {
    fprintf(stderr,"Uso: %s -d INDICE -p PORTA [-f HZ] [-g GANHO_10DB] [-w BW_HZ] [-s 512000|1024000]\n",p);
    fprintf(stderr,"  Exemplo: %s -d 0 -p 1241 -f 7150000 -g 6.0 -s 512000\n",p);
    fprintf(stderr,"  -g 6.0 equivale a 60 dB (como em miri_sdr). -s eh apenas taxa inicial TCP.\n");
}
int main(int argc,char **argv) {
    server_t *s=calloc(1,sizeof *s);
    if(!s) return 1;
    s->port=0;s->index=0;s->gain_db=60;s->frequency=7150000;
    s->bandwidth=1536000;s->output_rate=DEFAULT_RATE;s->decim=2;
    int opt;
    while((opt=getopt(argc,argv,"d:p:f:g:w:s:h"))!=-1) {
        switch(opt) {
        case 'd':s->index=atoi(optarg);break;
        case 'p':s->port=atoi(optarg);break;
        case 'f':s->frequency=(uint32_t)strtoul(optarg,NULL,10);break;
        case 'g':s->gain_db=(int)lrint(strtod(optarg,NULL)*10.0);break;
        case 'w':s->bandwidth=atoi(optarg);break;
        case 's':s->output_rate=(uint32_t)strtoul(optarg,NULL,10);break;
        case 'h':usage(argv[0]);free(s);return 0;
        default:usage(argv[0]);free(s);return 2;
        }
    }
    if(s->port<1||s->port>65535||s->index<0||s->gain_db<0||s->gain_db>70||
       s->frequency<100000||s->frequency>2000000000U||
       (s->output_rate!=512000&&s->output_rate!=1024000)) {
        usage(argv[0]);free(s);return 2;
    }
    s->decim=INPUT_RATE/s->output_rate;
    signal(SIGINT,on_signal);signal(SIGTERM,on_signal);signal(SIGPIPE,SIG_IGN);
    if(pthread_mutex_init(&s->capture.lock,NULL)!=0) {free(s);return 1;}
    s->notifyfd=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    s->capture.notifyfd=s->notifyfd;
    if(s->notifyfd<0) {perror("eventfd");pthread_mutex_destroy(&s->capture.lock);free(s);return 1;}
    int listener=make_listener(s->port);
    if(listener<0) {close(s->notifyfd);pthread_mutex_destroy(&s->capture.lock);free(s);return 1;}
    fprintf(stderr,"[native] escutando somente 127.0.0.1:%d, device %d; nenhum receptor aberto ate conectar\n",s->port,s->index);
    while(!stopping) {
        struct pollfd p={.fd=listener,.events=POLLIN};
        int r=poll(&p,1,1000);
        if(r<0) {if(errno==EINTR)continue;break;}
        if(r>0&&(p.revents&POLLIN)) {
            int client=accept(listener,NULL,NULL);
            if(client<0)continue;
            fprintf(stderr,"[native] WebSDR conectado\n");
            int snd=1048576; (void)setsockopt(client,SOL_SOCKET,SO_SNDBUF,&snd,sizeof snd);
            int nd=1; (void)setsockopt(client,IPPROTO_TCP,TCP_NODELAY,&nd,sizeof nd);
            (void)serve(s,client);
            close(client);
            fprintf(stderr,"[native] cliente desconectado\n");
        }
    }
    close(listener);close(s->notifyfd);
    pthread_mutex_destroy(&s->capture.lock);
    free(s);
    return 0;
}