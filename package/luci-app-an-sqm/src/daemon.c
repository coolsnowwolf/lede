/* SPDX-License-Identifier: GPL-2.0-only */
/* Queue only pre-offload client traffic. A verdict carries skb priority,
 * leaving packet marks alone. Separate hooks commit the conntrack class. */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_queue.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "engine.h"
#include "dns_hint.h"

#define TYPE(m) ((NFNL_SUBSYS_QUEUE<<8)|(m))
static int fd=-1;
static char generation[64], last_reset[64];
static uint32_t queue_id, command_seq;
static int dns_bound,ct_enabled;
static volatile sig_atomic_t done;
static void quit(int sig) { (void)sig; done=1; }
static uint64_t mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME,&t);
    return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
struct message {
    struct nlmsghdr h;
    struct nfgenmsg g;
    unsigned char extra[192];
};
static void init(struct message *m,unsigned type,unsigned queue)
{
    memset(m,0,sizeof(*m));
    m->h.nlmsg_len=NLMSG_LENGTH(sizeof(m->g));
    m->h.nlmsg_type=TYPE(type);
    m->h.nlmsg_flags=NLM_F_REQUEST;
    m->g.res_id=htons(queue);
}
static void attr(struct message *m,unsigned type,const void *data,unsigned len)
{
    unsigned total=NLA_HDRLEN+len;
    if (m->h.nlmsg_len+NLA_ALIGN(total)>sizeof(*m)) abort();
    struct nlattr *a=(void *)((unsigned char *)m+m->h.nlmsg_len);
    a->nla_type=type; a->nla_len=total;
    memcpy((unsigned char *)a+NLA_HDRLEN,data,len);
    m->h.nlmsg_len+=NLA_ALIGN(total);
}
static int transmit(struct message *m)
{
    struct sockaddr_nl kernel={.nl_family=AF_NETLINK};
    ssize_t n;
    do n=sendto(fd,m,m->h.nlmsg_len,0,(void *)&kernel,sizeof(kernel));
    while (n<0 && errno==EINTR);
    return n==(ssize_t)m->h.nlmsg_len;
}
/* ctnetlink_dump_id() uses (__force __be32)nf_ct_get_id(ct) without
 * a host-to-network conversion. Match the exact native u32 carried in
 * the driver's action cookie. This is not the NFQUEUE packet number. */
static uint32_t connection_id(const uint8_t *p,unsigned n)
{
    while (n>=NLA_HDRLEN) {
        const struct nlattr *a=(const void *)p;
        unsigned size=a->nla_len;
        if (size<NLA_HDRLEN || size>n) break;
        if ((a->nla_type & NLA_TYPE_MASK)==CTA_ID && size==NLA_HDRLEN+4) {
            uint32_t id;
            memcpy(&id,p+NLA_HDRLEN,4);
            return id;
        }
        if (NLA_ALIGN(size)>=n) break;
        p+=NLA_ALIGN(size); n-=NLA_ALIGN(size);
    }
    return 0;
}
static void verdict(struct nlmsghdr *h)
{
    if (h->nlmsg_len<NLMSG_LENGTH(sizeof(struct nfgenmsg))) return;
    struct nfgenmsg *g=NLMSG_DATA(h);
    unsigned queue=ntohs(g->res_id);
    unsigned n=h->nlmsg_len-NLMSG_LENGTH(sizeof(*g)), len=0;
    const uint8_t *p=(const uint8_t *)(g+1), *data=NULL;
    struct nfqnl_msg_verdict_hdr v={.verdict=htonl(1)};
    int id=0;
    struct nfqnl_msg_packet_hw hw={0};
    uint32_t priority=0,ctid=0;
    while (n>=NLA_HDRLEN) {
        const struct nlattr *a=(const void *)p;
        unsigned sz=a->nla_len;
        if (sz<NLA_HDRLEN || sz>n) break;
        if (a->nla_type==NFQA_PACKET_HDR && sz>=NLA_HDRLEN+4) {
            memcpy(&v.id,p+NLA_HDRLEN,4); id=1;
        } else if ((a->nla_type & NLA_TYPE_MASK)==NFQA_CT) {
            ctid=connection_id(p+NLA_HDRLEN,sz-NLA_HDRLEN);
        } else if (a->nla_type==NFQA_HWADDR && sz==NLA_HDRLEN+sizeof(hw)) {
            memcpy(&hw,p+NLA_HDRLEN,sizeof(hw));
        } else if (a->nla_type==NFQA_PRIORITY && sz==NLA_HDRLEN+4) {
            memcpy(&priority,p+NLA_HDRLEN,sizeof(priority));
            priority=ntohl(priority);
        } else if (a->nla_type==NFQA_PAYLOAD) {
            data=p+NLA_HDRLEN; len=sz-NLA_HDRLEN;
        }
        /* Zero-copy NFQA_PAYLOAD can be the unpadded final attribute. */
        if (NLA_ALIGN(sz)>=n) break;
        p+=NLA_ALIGN(sz); n-=NLA_ALIGN(sz);
    }
    if (!id) { st.lost++; return; }
    struct message msg;
    init(&msg,NFQNL_MSG_VERDICT,queue);
    attr(&msg,NFQA_VERDICT_HDR,&v,sizeof(v));
    if (active) {
        struct packet packet;
        int ok=data && packet_read(data,len,&packet);
        if (queue==AN_QUEUE) {
            uint32_t prio=AN_PARSE_FALLBACK;
            /* The source MAC of a reply belongs to the WAN next hop. */
            classifier_context(ctid,priority==AN_BYPASS && ntohs(hw.hw_addrlen)==6 ?
                               hw.hw_addr : NULL);
            if (!ok) st.malformed++;
            else if (priority==AN_REPLY) prio=engine_reply(&packet,mono());
            else if (priority==AN_BYPASS) prio=engine_packet(&packet,mono());
            else st.malformed++;
            classifier_context(0,NULL);
            prio=htonl(prio);
            attr(&msg,NFQA_PRIORITY,&prio,sizeof(prio));
        } else if (ok && queue==AN_DNS && classifier_dns(active) &&
                   !packet.truncated && packet.key.proto==17 && packet.key.sport==53) {
            st.dns_packets++;
            hint_learn(packet.key.dst,packet.data,packet.len,mono());
        }
    }
    if (!transmit(&msg)) {
        /* A permanently failed verdict can strand an entry in NFQUEUE.
         * Drop the listener and let procd rebind instead of filling it. */
        st.lost++;
        done=1;
    }
}
static int receive_one(unsigned seq)
{
    static union { struct nlmsghdr h; uint8_t data[65536]; } rx;
    struct sockaddr_nl addr={0};
    socklen_t length=sizeof(addr);
    ssize_t n=recvfrom(fd,rx.data,sizeof(rx.data),0,(void *)&addr,&length);
    if (n<0) {
        if (errno==ENOBUFS) {
            st.netlink_overrun++;
            st.lost++;
        }
        return (errno==EINTR || errno==ENOBUFS || errno==EAGAIN)?0:-1;
    }
    if (addr.nl_pid || !n) return 0;
    for (struct nlmsghdr *h=&rx.h;NLMSG_OK(h,n);h=NLMSG_NEXT(h,n)) {
        if (h->nlmsg_type==TYPE(NFQNL_MSG_PACKET)) verdict(h);
        if (h->nlmsg_type==NLMSG_ERROR && h->nlmsg_len>=NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
            struct nlmsgerr *err=NLMSG_DATA(h);
            if (seq && h->nlmsg_seq==seq) {
                if (!err->error) return 1;
                errno=-err->error;
                return -1;
            }
            if (err->error) {
                /* Hook removal can flush an in-flight packet after its
                 * NFQA notification, before this listener returns a verdict.
                 * There is no Q4 decision in the kernel for that packet. */
                if (err->msg.nlmsg_type==TYPE(NFQNL_MSG_VERDICT) &&
                    err->error==-ENOENT)
                    st.verdict_gone++;
                st.lost++;
            }
        }
    }
    return 0;
}
static int configure(unsigned queue,int enable)
{
    struct message m;
    struct nfqnl_msg_config_cmd cmd={.command=enable?NFQNL_CFG_CMD_BIND:NFQNL_CFG_CMD_UNBIND,.pf=htons(AF_INET)};
    struct nfqnl_msg_config_params p={.copy_range=htonl(9216),.copy_mode=NFQNL_COPY_PACKET};
    uint32_t max=htonl(512), flags=htonl(NFQA_CFG_F_FAIL_OPEN|NFQA_CFG_F_GSO);
    if (queue==AN_QUEUE && ct_enabled) flags|=htonl(NFQA_CFG_F_CONNTRACK);
    init(&m,NFQNL_MSG_CONFIG,queue);
    m.h.nlmsg_flags|=NLM_F_ACK;
    if (!++command_seq) command_seq++;
    m.h.nlmsg_seq=command_seq;
    attr(&m,NFQA_CFG_CMD,&cmd,sizeof(cmd));
    if (enable) {
        attr(&m,NFQA_CFG_PARAMS,&p,sizeof(p));
        attr(&m,NFQA_CFG_QUEUE_MAXLEN,&max,sizeof(max));
        attr(&m,NFQA_CFG_MASK,&flags,sizeof(flags));
        attr(&m,NFQA_CFG_FLAGS,&flags,sizeof(flags));
    }
    if (!transmit(&m)) return 0;
    uint64_t until=mono()+1000;
    while (mono()<until) {
        struct pollfd pfd={.fd=fd,.events=POLLIN};
        if (poll(&pfd,1,100)>0) {
            int r=receive_one(command_seq);
            if (r) return r>0;
        }
    }
    errno=ETIMEDOUT;
    return 0;
}
static int primary(void)
{
    /* A successful in-kernel module autoload requests one retry. The
     * optional annotation must not prevent hardware scheduling. */
    ct_enabled=1;
    if (configure(AN_QUEUE,1)) return 1;
    if (errno==EAGAIN && configure(AN_QUEUE,1)) return 1;
    if (errno!=EOPNOTSUPP && errno!=EAGAIN) return 0;
    ct_enabled=0;
    return configure(AN_QUEUE,1);
}
static void close_queues(void)
{
    if (fd>=0) close(fd);
    fd=-1;
    dns_bound=0;
    queue_id=0;
}
static int connect_queues(int dns,char *why,size_t size)
{
    int fresh=fd<0;
    if (fresh) {
        int n=4*1024*1024;
        struct sockaddr_nl addr={.nl_family=AF_NETLINK};
        socklen_t len=sizeof(addr);
        fd=socket(AF_NETLINK,SOCK_RAW|SOCK_CLOEXEC,NETLINK_NETFILTER);
        if (fd>=0) setsockopt(fd,SOL_SOCKET,SO_RCVBUF,&n,sizeof(n));
        if (fd<0 || bind(fd,(void *)&addr,sizeof(addr)) ||
            getsockname(fd,(void *)&addr,&len) || !primary()) {
            snprintf(why,size,"NFQUEUE 7581: %s",strerror(errno));
            close_queues();
            return 0;
        }
        queue_id=addr.nl_pid;
    }
    /* DNS hints are optional. A failed opt-in must leave an already
     * running primary queue and the previous classifier intact. */
    if (dns_bound!=!!dns) {
        if (!configure(AN_DNS,dns)) {
            int err=errno;
            snprintf(why,size,"NFQUEUE 7582: %s",strerror(err));
            if (fresh) close_queues();
            else if (err==ETIMEDOUT) done=1; /* rebind after ambiguous ACK */
            return 0;
        }
        dns_bound=!!dns;
    }
    return 1;
}
static int publish(void)
{
    FILE *f=fopen(AN_DIR "l7.tmp","w");
    if (!f) return 0;
    fprintf(f,"{\"token\":\"%s\",\"time\":%lld,\"uptime\":%llu,",generation,
            (long long)time(NULL),(unsigned long long)(mono()/1000));
    fprintf(f,"\"queue_id\":%u,\"reset_id\":\"%s\",",queue_id,last_reset);
    fprintf(f,"\"ct_metadata\":%s,",ct_enabled?"true":"false");
    classifier_report(f);
    fputs("}\n",f);
    int failed=ferror(f);
    if (fclose(f) || failed || rename(AN_DIR "l7.tmp",AN_DIR "l7.json")) {
        unlink(AN_DIR "l7.tmp");
        return 0;
    }
    return 1;
}
/* The bounded root-only reply lives in tmpfs. Keep file names constant,
 * identify each request by a nonce and publish only a complete snapshot. */
static uint64_t link_expiry;
static void forget_links(void)
{
    unlink(AN_DIR "links");
    unlink(AN_DIR "links.tmp");
    link_expiry=0;
}
static void service_links(uint64_t now)
{
    if (link_expiry && now>=link_expiry) forget_links();
    FILE *r=fopen(AN_DIR "links.req","r");
    if (!r) return;
    char nonce[37]={0};
    int valid=fscanf(r,"%36[0-9a-f-]",nonce)==1 && strlen(nonce)==36;
    fclose(r);
    if (unlink(AN_DIR "links.req") || !valid || !active || !ct_enabled) return;
    FILE *f=fopen(AN_DIR "links.tmp","w");
    if (!f) return;
    fprintf(f,"%s %s %s\n",nonce,generation,last_reset[0]?last_reset:"-");
    classifier_links(f);
    int failed=ferror(f);
    if (fclose(f) || failed || rename(AN_DIR "links.tmp",AN_DIR "links")) {
        unlink(AN_DIR "links.tmp");
        return;
    }
    link_expiry=now+5000;
}
static void release(void)
{
    close_queues();
    forget_links();
    if (active) { classifier_free(active); active=NULL; flows_clear(); hint_clear(); }
    unlink(AN_DIR "l7.json");
}
static void reload(void)
{
    char mode[8],tok[64],why[256]="",line[128];
    FILE *f=fopen(AN_CFG,"r");
    if (!f) return;
    if (!fgets(line,sizeof(line),f) || sscanf(line,"%7s %63[0-9a-f-]",mode,tok)!=2) {
        fclose(f); return;
    }
    int ok=0;
    if (!strcmp(mode,"stop")) { release(); ok=1; }
    else if (!strcmp(mode,"run") && active && !strcmp(tok,generation)) {
        /* Restoring an old request after a rejected reload must not reset
         * the original classifier, statistics or in-progress TCP streams. */
        ok=publish();
        if (!ok) snprintf(why,sizeof(why),"cannot publish classifier state");
    } else if (!strcmp(mode,"run")) {
        struct classifier *c=classifier_load(f,why,sizeof(why));
        if (c && connect_queues(classifier_dns(c),why,sizeof(why))) {
            classifier_free(active); active=c;
            strcpy(generation,tok);
            flows_clear(); hint_clear(); classifier_reset(); forget_links();
            ok=publish();
            if (!ok) snprintf(why,sizeof(why),"cannot publish classifier state");
        } else classifier_free(c);
    }
    fclose(f);
    f=fopen(AN_DIR "ack.tmp","w");
    if (!f) return;
    /* The heartbeat may be lost while the netlink socket is still
     * bound. Confirm the listener independently with every command. */
    fprintf(f,"{\"token\":\"%s\",\"ok\":%s,\"queue_id\":%u,\"message\":",
            tok,ok?"true":"false",queue_id);
    json_string(f,why); fputs("}\n",f);
    int failed=ferror(f);
    if (!fclose(f) && !failed) rename(AN_DIR "ack.tmp",AN_DIR "engine.ack");
}
/* JSON lines: versioned database summary followed by one row per ID.
 * Streamed to the RPC reader. No rule text, icon data or flow tuples. */
static int inspect(const char *path,int catalog)
{
    char why[256]="";
    struct oaf_db *db=oaf_load(path,why,sizeof(why));
    struct oaf_entry *rows=NULL;
    if (!db) { fprintf(stderr,"%s\n",why); return 1; }
    if (catalog && !(rows=oaf_catalog(db))) { oaf_free(db); return 1; }
    db_report(stdout,db);
    putchar('\n');
    for (uint32_t i=0;rows && i<oaf_info(db)->apps;i++) {
        const struct oaf_entry *r=rows+i;
        printf("{\"id\":%u,\"domains\":%u,\"signatures\":%u,\"ports\":%u,\"name\":",
               r->id,r->domains,r->signatures,r->ports);
        json_string(stdout,r->name);
        printf(",\"categories\":[");
        const char *sep="";
        for (int c=0;c<=12;c++)
            if (r->categories & (1u<<c)) { printf("%s%d",sep,c); sep=","; }
        printf("],\"queues\":[");
        for (int j=0;j<8;j++) printf("%s%u",j?",":"",r->queues[j]);
        puts("]}");
    }
    free(rows);
    oaf_free(db);
    return fflush(stdout) || ferror(stdout) ? 1 : 0;
}
/* One bounded response per request. A fresh, complete validation also
 * checks that the two assets belong to the same database generation.
 * The output can contain binary data and is never written to /www. */
static int artwork(const char *path, const char *arg)
{
    const unsigned block = 24576;
    struct oaf_artwork art;
    char why[128], *end;
    unsigned long offset;

    if (!*arg || strspn(arg, "0123456789") != strlen(arg))
        return 2;
    offset = strtoul(arg, &end, 10);
    if (*end || offset >= 524288 || offset % block)
        return 2;
    struct oaf_db *db = oaf_load_artwork(path, why, sizeof(why), &art);
    if (!db) {
        fprintf(stderr, "%s\n", why);
        return 1;
    }
    size_t total = art.sprite + art.grid;
    int ret = 1;
    if (offset && offset >= total)
        goto out;
    size_t n = total - offset;
    if (n > block)
        n = block;
    if (printf("{\"crc32\":%u,\"sprite\":%u,\"grid\":%u,\"offset\":%lu}\n",
               oaf_info(db)->crc32, art.sprite, art.grid, offset) < 0)
        goto out;
    if (n && fwrite(art.data + offset, 1, n, stdout) != n)
        goto out;
    ret = fflush(stdout) || ferror(stdout) ? 1 : 0;
out:
    free(art.data);
    oaf_free(db);
    return ret;
}

int main(int argc,char **argv)
{
    char why[256]="";
    if (argc==4 && !strcmp(argv[1],"--icons"))
        return artwork(argv[2], argv[3]);
    if (argc==3 && (!strcmp(argv[1],"--inspect") || !strcmp(argv[1],"--catalog")))
        return inspect(argv[2],!strcmp(argv[1],"--catalog"));
    if (argc==3 && !strcmp(argv[1],"--verify")) {
        FILE *f=fopen(argv[2],"r");
        if (!f) return 1;
        struct classifier *c=classifier_load(f,why,sizeof(why));
        fclose(f);
        if (!c) { fprintf(stderr,"%s\n",why); return 1; }
        classifier_free(c); return 0;
    }
    if (argc!=2 || strcmp(argv[1],"serve")) return 2;
    umask(0077);
    if (mkdir(AN_DIR,0700) && errno!=EEXIST) return 1;
    signal(SIGTERM,quit); signal(SIGINT,quit);
    uint64_t check=0,report=0;
    struct stat last={0};
    while (!done) {
        uint64_t now=mono();
        if (now>=check) {
            struct stat s;
            if (!stat(AN_CFG,&s) && (last.st_ino!=s.st_ino ||
                last.st_mtim.tv_sec!=s.st_mtim.tv_sec || last.st_mtim.tv_nsec!=s.st_mtim.tv_nsec)) {
                last=s; reload();
            }
            FILE *reset=fopen(AN_DIR "reset","r");
            if (reset) {
                char id[64]="";
                int valid=fscanf(reset,"%63[0-9a-f-]",id)==1;
                fclose(reset);
                if (!unlink(AN_DIR "reset") && valid && active) {
                    strcpy(last_reset,id);
                    classifier_reset(); forget_links();
                    report=0;
                }
            }
            if (active && ct_enabled) service_links(now);
            check=now+100;
        }
        if (active && now>=report) { flows_expire(mono()); publish(); report=now+1000; }
        struct pollfd pfd={.fd=fd,.events=POLLIN};
        int rc=poll(&pfd,1,100);
        if ((rc<0 && errno!=EINTR) || (rc>0 && receive_one(0)<0)) {
            release(); return 1;
        }
    }
    release();
    return 0;
}
