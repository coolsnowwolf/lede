/* SPDX-License-Identifier: GPL-2.0-only */
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <ctype.h>
#include <sys/stat.h>
#include "engine.h"
#include "dns_hint.h"

struct stats st;
struct classifier *active;
enum { UNKNOWN, PROTOCOL, PORT, HINT, DOMAIN, SIGNATURE, CUSTOM_HOST, CUSTOM_PORT };
enum { CLIENT, APP, CATEGORY, PROTO, ALPN };
enum { ANY_EVIDENCE, DIRECT_EVIDENCE, DNS_EVIDENCE, PORT_EVIDENCE };
#define DOMAIN_BUCKETS 2048u
#define MAX_MAPS 512u
static uint64_t map_hits[MAX_MAPS];
static const uint8_t mapped[12]={0,0,0,0,0,0,0,0,0,0,255,255};
struct rule {
    unsigned q, proto, count;
    uint16_t lo[16], hi[16], next;
    char domain[254], label[81];
};
struct mapping {
    unsigned type, id, q, from, to;
    unsigned family, bits, days, evidence;
    uint16_t section, ordinal;
    unsigned char ip[16];
    char value[64];
};
struct classifier {
    int dns, timed;
    struct oaf_db *db;
    unsigned nr, nm, count[4];
    struct rule rules[2048];
    struct mapping maps[MAX_MAPS];
    uint16_t domains[DOMAIN_BUCKETS];
    uint16_t *ports[2];
};
static struct row {
    char label[81];
    unsigned id, category, method, q, next;
    uint64_t flows;
} top[4096];
static unsigned rows, index_head[2048];
/* Store references to aggregate rows, never addresses of remote servers,
 * DNS names, HTTP paths or TLS data. Counts are exact for admitted slots. */
#define CLIENTS 512u
#define PROFILE_TOP 3u
#define PROFILE_SLOTS (CLIENTS*64u)
#define PROFILE_BUCKETS 8192u
/* Share the original 32768 records across clients. A fixed 64 per
 * address used to freeze a busy user's top three early in the day.
 * Reserve three places for every other address, even under pressure. */
static struct client {
    uint8_t ip[16];
    uint16_t leaders[PROFILE_TOP], size;
} clients[CLIENTS];
static struct sample {
    uint64_t hits, inferred;
    uint16_t owner, row, next;
} samples[PROFILE_SLOTS];
#if PROFILE_SLOTS > UINT16_MAX
#error "Profile indices must fit in 16 bits, zero is reserved"
#endif
static uint16_t sample_heads[PROFILE_BUCKETS];
static unsigned num_samples, reserved=CLIENTS*PROFILE_TOP;
static unsigned num_clients, client_heads[CLIENTS], client_next[CLIENTS];
static uint64_t omitted;

/* One short-lived association table per classifier generation. The
 * NFQUEUE conntrack id is opaque and may be recycled. Check the original
 * direction, endpoints, ports, queue and time again in bindings.lua.
 * Store neither peer addresses nor payloads in the export. */
#define LINK_BUCKETS 1024
#define LINK_WAYS 4
/* Only per-connection evidence can explain a final queue. Two flows
 * grouped under the same app need not have matched the same rule. */
enum { NO_POLICY, TIME_RULE, FIXED_HOST, APP_MAP };
enum { NO_RULE, USER_RULE, DB_RULE };
struct reason {
    uint16_t rule, ordinal;
    uint8_t origin, section, proto, base, ech;
};
struct association {
    uint64_t ms;
    uint32_t id, tuple;
    unsigned row;
    struct reason why;
};
static struct association links[LINK_BUCKETS][LINK_WAYS];
static uint32_t current_id;
/* The packet context belongs to this one synchronous NFQUEUE verdict.
 * MAC is only a scheduling selector, never an authenticated identity. */
static uint8_t source_mac[6];
static const uint8_t no_mac[6];
static int unicast_mac(const uint8_t *addr)
{
    return addr && !(addr[0]&1) && memcmp(addr,no_mac,6)!=0;
}
void classifier_context(uint32_t ctid, const uint8_t *lan_mac)
{
    current_id=ctid;
    memcpy(source_mac,unicast_mac(lan_mac) ? lan_mac : no_mac,6);
}
const uint8_t *classifier_mac(void)
{
    return source_mac;
}
uint32_t classifier_id(void)
{
    return current_id;
}
static uint32_t tuple_key(const struct flow_key *k)
{
    uint32_t h=k->proto;
    for (unsigned i=0;i<16;i++) h=h*65599u+k->src[i];
    for (unsigned i=0;i<16;i++) h=h*65599u+k->dst[i];
    h=h*65599u+k->sport;
    return h*65599u+k->dport;
}
static void associate(const struct flow_key *k,uint64_t ms,unsigned row,struct reason why)
{
    if (!current_id) { st.no_ct++; return; }
    struct association *set=links[current_id%LINK_BUCKETS], *slot=set;
    uint32_t tuple=tuple_key(k);
    for (int i=0;i<LINK_WAYS;i++) {
        struct association *e=set+i;
        if (e->id==current_id) {
            if (e->tuple!=tuple) st.link_evictions++;
            slot=e;
            break;
        }
        if (!e->id || e->ms<slot->ms) slot=e;
    }
    if (slot->id && slot->id!=current_id) st.link_evictions++;
    *slot=(struct association){ms,current_id,tuple,row,why};
    st.linked++;
}
/* Requested explicitly, never part of the periodic status response.
 * Indices refer to the same generation as top[] and are cleared with it. */
void classifier_links(FILE *f)
{
    for (unsigned i=0;i<LINK_BUCKETS;i++) {
        for (unsigned j=0;j<LINK_WAYS;j++) {
            const struct association *a=&links[i][j];
            if (!a->id) continue;
            const struct row *r=top+a->row-1;
            fprintf(f,"%08x %u %llu %u %u %u %u ",a->id,a->tuple,(unsigned long long)a->ms,
                    r->q,r->method,r->id,r->category);
            const struct reason *d=&a->why;
            fprintf(f,"%s %u %u:%u %u:%u %u ",l7_name(d->proto),d->base,d->origin,d->rule,
                    d->section,d->ordinal,d->ech);
            json_string(f,r->label);
            fputc('\n',f);
        }
    }
}
void classifier_reset(void)
{
    memset(&st,0,sizeof(st)); rows=0;
    memset(links,0,sizeof(links)); classifier_context(0,NULL);
    memset(index_head,0,sizeof(index_head));
    memset(map_hits,0,sizeof(map_hits));
    num_clients=0; omitted=0;
    num_samples=0; reserved=CLIENTS*PROFILE_TOP;
    memset(sample_heads,0,sizeof(sample_heads));
    memset(client_heads,0,sizeof(client_heads));
    memset(clients,0,sizeof(clients));
}
int classifier_dns(const struct classifier *c) { return c && c->dns; }
void classifier_free(struct classifier *c)
{
    if (c) { oaf_free(c->db); free(c->ports[0]); free(c->ports[1]); free(c); }
}
static int parse_rule(struct classifier *c, char *line)
{
    if (c->nr>=2048) return 0;
    struct rule *r=c->rules+c->nr++;
    char proto[5], ports[193], tail;
    if (sscanf(line,"rule %u %4s %192s %253s %80[^\n]%c",
               &r->q,proto,ports,r->domain,r->label,&tail)!=5 || r->q>7) return 0;
    if (!strcmp(proto,"tcp")) r->proto=6;
    else if (!strcmp(proto,"udp")) r->proto=17;
    else if (strcmp(proto,"any")) return 0;
    if (!strcmp(r->domain,"-")) r->domain[0]=0;
    if (!strcmp(ports,"-")) return !!r->domain[0];
    if (ports[0]==',' || ports[strlen(ports)-1]==',' || strstr(ports,",,")) return 0;
    for (char *s=strtok(ports,",");s;s=strtok(NULL,",")) {
        unsigned a,b;
        if (sscanf(s,"%u-%u%c",&a,&b,&tail)!=2) {
            if (sscanf(s,"%u%c",&a,&tail)!=1) return 0;
            b=a;
        }
        if (!a || b<a || b>65535 || r->count>=16) return 0;
        r->lo[r->count]=a; r->hi[r->count++]=b;
    }
    return !!r->count;
}
static int decimal(const char *s,unsigned max,unsigned *out)
{
    unsigned value=0;
    if (!s || !*s) return 0;
    while (*s) {
        unsigned d=(unsigned char)*s++-'0';
        if (d>9 || value>max/10 || (value==max/10 && d>max%10)) return 0;
        value=value*10+d;
    }
    *out=value;
    return 1;
}
enum { SOURCE_MAC = 1 };
static int parse_mac(uint8_t *out,const char *s)
{
    if (strlen(s)!=17) return 0;
    for (unsigned i=0;i<6;i++) {
        const char *p=s+3*i;
        if ((i<5 && p[2]!=':') || !isxdigit((unsigned char)p[0]) ||
            !isxdigit((unsigned char)p[1])) return 0;
        char octet[]={p[0],p[1],0};
        out[i]=(uint8_t)strtoul(octet,NULL,16);
    }
    return unicast_mac(out);
}
static int source_net(struct mapping *m,char *s)
{
    if (!s) return 0;
    if (!strcmp(s,"*")) return 1;
    uint8_t mac[6];
    if (parse_mac(mac,s)) {
        memcpy(m->ip,mac,6);
        m->family=SOURCE_MAC;
        return 1;
    }
    char *slash=strchr(s,'/');
    if (slash) *slash++=0;
    if (inet_pton(AF_INET,s,m->ip+12)==1) {
        m->family=4;
        m->bits=32;
        m->ip[10]=m->ip[11]=255;
        if (slash && !decimal(slash,32,&m->bits)) return 0;
        m->bits+=96;
    } else if (inet_pton(AF_INET6,s,m->ip)==1 && memcmp(m->ip,mapped,12)) {
        m->family=6;
        m->bits=128;
        if (slash && !decimal(slash,128,&m->bits)) return 0;
    } else return 0;
    for (unsigned j=m->bits;j<128;j++)
        if (m->ip[j/8] & (128u>>(j%8))) return 0;
    return 1;
}
static int parse_map(struct classifier *c,char *line)
{
    if (c->nm>=MAX_MAPS) return 0;
    struct mapping *m=c->maps+c->nm++;
    char *state, *cmd=strtok_r(line," ",&state);
    if (!cmd) return 0;
    if (!strcmp(cmd,"host")) {
        if (!source_net(m,strtok_r(NULL," ",&state))) return 0;
    } else if (!strcmp(cmd,"map")) {
        char *type=strtok_r(NULL," ",&state);
        char *v=strtok_r(NULL," ",&state);
        if (!type || !v || strlen(v)>=sizeof(m->value)) return 0;
        if (!strcmp(type,"app")) {
            m->type=APP;
            if (!decimal(v,65535,&m->id) || !m->id) return 0;
        } else if (!strcmp(type,"category")) {
            m->type=CATEGORY;
            if (!decimal(v,12,&m->id)) return 0;
        } else if (!strcmp(type,"proto")) {
            m->type=PROTO;
            while (m->id<L7_COUNT && strcmp(v,l7_name((enum l7_proto)m->id))) m->id++;
            if (m->id>=L7_COUNT) return 0;
        } else if (!strcmp(type,"alpn")) {
            m->type=ALPN;
            if (strspn(v,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._+/-")!=strlen(v))
                return 0;
            strcpy(m->value,v);
        } else return 0;
    } else return 0;
    if (!decimal(strtok_r(NULL," ",&state),7,&m->q) ||
        !decimal(strtok_r(NULL," ",&state),1439,&m->from) ||
        !decimal(strtok_r(NULL," ",&state),1439,&m->to) ||
        (m->from && m->from==m->to)) return 0;
    unsigned seen=0;
    for (char *arg=strtok_r(NULL," ",&state);arg;arg=strtok_r(NULL," ",&state)) {
        if (!strncmp(arg,"src=",4) && m->type!=CLIENT && !(seen&1)) {
            if (!source_net(m,arg+4)) return 0;
            seen|=1;
        } else if (!strncmp(arg,"days=",5) && !(seen&2)) {
            for (const char *s=arg+5;*s;s++) {
                unsigned d=(unsigned char)*s-'1';
                if (d>=7 || (m->days&(1u<<d))) return 0;
                m->days|=1u<<d;
            }
            if (!m->days) return 0;
            seen|=2;
        } else if (!strncmp(arg,"evidence=",9) && m->type!=CLIENT && !(seen&4)) {
            const char *v=arg+9;
            if (!strcmp(v,"direct")) m->evidence=DIRECT_EVIDENCE;
            else if (!strcmp(v,"dns")) m->evidence=DNS_EVIDENCE;
            else if (!strcmp(v,"port")) m->evidence=PORT_EVIDENCE;
            else return 0;
            seen|=4;
        } else return 0;
    }
    if (m->days || m->from!=m->to) c->timed=1;
    m->section=m->type!=CLIENT ? APP_MAP : (m->from!=m->to || m->days) ? TIME_RULE : FIXED_HOST;
    m->ordinal=++c->count[m->section];
    return 1;
}

/* Preserve line order even when a more specific suffix hashes to another
 * bucket. Index only port-only rules by destination port. A protocol
 * without such rules does not allocate a 128 KiB lookup table. */
static int index_rules(struct classifier *c)
{
    for (unsigned i=c->nr;i;i--) {
        struct rule *r=&c->rules[i-1];
        if (!*r->domain) continue;
        unsigned hash=2166136261u;
        for (size_t j=strlen(r->domain);j;j--)
            hash=(hash^(unsigned char)r->domain[j-1])*16777619u;
        unsigned slot=hash%DOMAIN_BUCKETS;
        r->next=c->domains[slot];
        c->domains[slot]=(uint16_t)i;
    }
    for (unsigned b=0;b<2;b++) {
        uint64_t used[1024]={0};
        for (unsigned i=0;i<c->nr;i++) {
            struct rule *r=&c->rules[i];
            if (*r->domain || (r->proto && r->proto!=(b?17u:6u))) continue;
            if (!c->ports[b]) {
                c->ports[b]=calloc(65536,sizeof(uint16_t));
                if (!c->ports[b]) return 0;
            }
            for (unsigned j=0;j<r->count;j++) {
                unsigned lo=r->lo[j], hi=r->hi[j];
                for (unsigned w=lo/64;w<=hi/64;w++) {
                    uint64_t mask=~used[w];
                    if (w==lo/64) mask&=UINT64_MAX<<(lo%64);
                    if (w==hi/64) mask&=UINT64_MAX>>(63-hi%64);
                    used[w]|=mask;
                    while (mask) {
                        unsigned port=w*64u+(unsigned)__builtin_ctzll(mask);
                        c->ports[b][port]=(uint16_t)(i+1);
                        mask&=mask-1;
                    }
                }
            }
        }
    }
    return 1;
}
/* OpenWrt patches musl to read /etc/TZ on routers without zoneinfo.
 * A static executable built using another toolchain does not have this patch.
 * Follow both OpenWrt clock modes, but respect an explicit TZ at startup.
 * Called only at policy installation and periodic snapshots, never per packet. */
#ifndef AN_TZ_FILE
#define AN_TZ_FILE "/etc/TZ"
#endif
static void sync_timezone(void)
{
    static int external=-1, from_file;
    static struct stat last;
    const char *tz=getenv("TZ");
    if (external<0) external=tz && *tz;
    if (external) return;
    FILE *file=fopen(AN_TZ_FILE,"r");
    if (file) {
        char zone[256];
        int ok=fgets(zone,sizeof(zone),file)!=NULL && !ferror(file);
        if (ok && !strpbrk(zone,"\r\n") && !feof(file)) ok=0;
        fclose(file);
        if (!ok) return;
        zone[strcspn(zone,"\r\n")]=0;
        if (!*zone) return;
        if ((!tz || strcmp(tz,zone)) && setenv("TZ",zone,1)==0) {
            from_file=1;
            tzset();
        }
    } else if (errno==ENOENT) {
        struct stat s={0};
        /* /etc/localtime may be replaced by a different zoneinfo symlink.
         * musl caches the path string; force a fresh lookup when it changes. */
        if (stat("/etc/localtime",&s)<0 && errno!=ENOENT) return;
        if (from_file || tz || s.st_dev!=last.st_dev ||
            s.st_ino!=last.st_ino || s.st_mtime!=last.st_mtime) {
            if (setenv("TZ","UTC0",1)) return;
            tzset();
            unsetenv("TZ");
            tzset();
            last=s;
            from_file=0;
        }
    }
}
struct classifier *classifier_load(FILE *f, char *why, size_t size)
{
    char line[768];
    unsigned n=0;
    struct classifier *c=calloc(1,sizeof(*c));
    if (!c) { snprintf(why,size,"allocation failed"); return NULL; }
    while (fgets(line,sizeof(line),f)) {
        n++;
        line[strcspn(line,"\r\n")]=0;
        if (!strcmp(line,"db 1") && !c->db) {
            c->db=oaf_load(AN_DB,why,size);
            if (!c->db) { classifier_free(c); return NULL; }
        } else if (!strcmp(line,"db 0")) continue;
        else if (!strcmp(line,"dns 1")) c->dns=1;
        else if (!strcmp(line,"dns 0")) c->dns=0;
        else if (!(!strncmp(line,"rule ",5)?parse_rule(c,line):parse_map(c,line))) goto bad;
    }
    if (!ferror(f)) {
        if (!index_rules(c)) {
            classifier_free(c);
            snprintf(why,size,"rule index allocation failed");
            return NULL;
        }
        if (c->timed) sync_timezone();
        return c;
    }
bad:
    classifier_free(c);
    snprintf(why,size,"invalid classifier line %u",n);
    return NULL;
}
static const struct rule *custom(const struct classifier *c,const struct flow_key *k,
                                 const char *host)
{
    if (!host) {
        const uint16_t *ports=c->ports[k->proto==17];
        return ports && ports[k->dport] ? &c->rules[ports[k->dport]-1] : NULL;
    }
    unsigned best=c->nr+1, hash=2166136261u;
    for (const char *s=host+strlen(host);s>host;) {
        hash=(hash^(unsigned char)*--s)*16777619u;
        if (s>host && s[-1]!='.') continue;
        for (unsigned i=c->domains[hash%DOMAIN_BUCKETS];i && i<best;i=c->rules[i-1].next) {
            const struct rule *r=&c->rules[i-1];
            if ((r->proto && r->proto!=k->proto) || strcmp(s,r->domain)) continue;
            if (!r->count) best=i;
            for (unsigned j=0;j<r->count;j++)
                if (k->dport>=r->lo[j] && k->dport<=r->hi[j]) { best=i; break; }
        }
    }
    return best<=c->nr ? &c->rules[best-1] : NULL;
}
static void record(const struct flow_key *k,const char *label,unsigned id,unsigned cat,
                   unsigned method,unsigned q,uint64_t now,struct reason why)
{
    const uint8_t *ip=k->src;
    unsigned hash=(id<<4) ^ (cat<<12) ^ (method<<8) ^ q;
    for (const unsigned char *p=(const void *)label;*p;p++) hash=hash*33u+*p;
    unsigned b=hash%2048, i;
    for (i=index_head[b];i;i=top[i-1].next) {
        struct row *r=top+i-1;
        if (r->id==id && r->method==method && r->q==q && r->category==cat &&
            !strcmp(r->label,label)) break;
    }
    if (!i) {
        if (rows==4096) { omitted++; return; }
        struct row *r=top+rows;
        snprintf(r->label,sizeof(r->label),"%s",label);
        r->id=id; r->category=cat; r->method=method; r->q=q; r->flows=0;
        r->next=index_head[b]; i=index_head[b]=++rows;
    }
    top[i-1].flows++;
    associate(k,now,i,why);
    unsigned key=0, j;
    for (int n=0;n<16;n++) key=key*33u+ip[n];
    key%=CLIENTS;
    for (j=client_heads[key];j;j=client_next[j-1])
        if (!memcmp(clients[j-1].ip,ip,16)) break;
    if (!j) {
        if (num_clients==CLIENTS) { omitted++; return; }
        memcpy(clients[num_clients].ip,ip,16);
        client_next[num_clients]=client_heads[key];
        j=client_heads[key]=++num_clients;
    }
    struct client *c=clients+j-1;
    /* Coalesce evidence for one app and queue, but retain the exact
     * DNS-inferred count. The linked row may change to a direct match. */
    unsigned ph=(j*2654435761u)^(id*65599u)^q;
    for (const unsigned char *p=(const void *)label;*p;p++) ph=ph*33u+*p;
    ph=(ph^(ph>>16))%PROFILE_BUCKETS;
    uint16_t slot;
    for (slot=sample_heads[ph];slot;slot=samples[slot-1].next) {
        struct sample *e=samples+slot-1;
        if (e->owner!=j) continue;
        struct row *a=top+e->row-1;
        if (a->id==id && a->q==q && !strcmp(a->label,label)) break;
    }
    if (!slot) {
        if (num_samples>=PROFILE_SLOTS ||
            (c->size>=PROFILE_TOP && num_samples>=PROFILE_SLOTS-reserved)) {
            omitted++;
            return;
        }
        slot=++num_samples;
        samples[slot-1]=(struct sample){.owner=j,.row=i,.next=sample_heads[ph]};
        sample_heads[ph]=slot;
    }
    struct sample *e=samples+slot-1;
    e->hits++;
    if (method==HINT) e->inferred++;
    else if (top[e->row-1].method==HINT) e->row=i;
    unsigned pos=0;
    while (pos<c->size && c->leaders[pos]!=slot) pos++;
    if (pos==c->size) {
        if (pos<PROFILE_TOP) { c->size++; reserved--; }
        else if (samples[c->leaders[--pos]-1].hits>=e->hits) return;
    }
    while (pos && samples[c->leaders[pos-1]-1].hits<e->hits) {
        c->leaders[pos]=c->leaders[pos-1];
        pos--;
    }
    c->leaders[pos]=slot;
}
struct moment { int minute, weekday; };

/* Weekdays use the local day on which the interval starts. Monday
 * 22:00-06:00 therefore includes early Tuesday, excluding 06:00. */
static int in_window(const struct mapping *m,int minute,int weekday)
{
    unsigned a=(unsigned)minute;
    if (m->from<m->to) {
        if (a<m->from || a>=m->to) return 0;
    } else if (m->from>m->to) {
        if (a>=m->to && a<m->from) return 0;
        if (a<m->to) weekday=(weekday+6)%7;
    }
    return !m->days || (m->days&(1u<<weekday));
}
static int match_map(const struct mapping *m,const struct flow_key *k,
                     const struct l7_info *l,const struct oaf_hit *h,
                     unsigned method,struct moment *clock)
{
    if (m->family==SOURCE_MAC) {
        if (memcmp(source_mac,m->ip,6)) return 0;
    } else if (m->family) {
        unsigned bits=m->bits, bytes=bits/8;
        int v4=!memcmp(k->src,mapped,12);
        if ((m->family==4)!=v4 || memcmp(k->src,m->ip,bytes)) return 0;
        if (bits%8 && ((k->src[bytes]^m->ip[bytes]) & (0xffu<<(8-bits%8)))) return 0;
    }
    if (m->evidence) {
        int direct=method==PROTOCOL || method==DOMAIN || method==SIGNATURE || method==CUSTOM_HOST;
        if ((m->evidence==DIRECT_EVIDENCE && !direct) ||
            (m->evidence==DNS_EVIDENCE && method!=HINT) ||
            (m->evidence==PORT_EVIDENCE && method!=CUSTOM_PORT && method!=PORT))
            return 0;
    }
    switch (m->type) {
    case CLIENT: break;
    case APP: if (h->app_id!=m->id) return 0; break;
    case CATEGORY: if (!h->kind || h->category!=m->id) return 0; break;
    case PROTO:
        if ((unsigned)l->proto!=m->id && !(m->id==L7_HTTP && l->proto==L7_WEBSOCKET) &&
            !(m->id==L7_BITTORRENT && (l->proto==L7_BT_DHT || l->proto==L7_BT_TRACKER)))
            return 0;
        break;
    case ALPN: if (strcmp(m->value,l->alpn)) return 0; break;
    default: return 0;
    }
    if (!m->days && m->from==m->to) return 1;
    if (clock->minute<0) {
        struct tm tm;
        time_t t=time(NULL);
        if (!localtime_r(&t,&tm)) return 0;
        clock->minute=tm.tm_hour*60+tm.tm_min;
        clock->weekday=(tm.tm_wday+6)%7;
    }
    return in_window(m,clock->minute,clock->weekday);
}
uint32_t classify(const struct flow_key *k,const uint8_t *buf,size_t len,
                  const struct l7_info *l,int partial,uint64_t now)
{
    static const uint8_t defaults[L7_COUNT]={
        [L7_NONE]=4, [L7_TLS]=4, [L7_HTTP]=3, [L7_DNS]=0, [L7_QUIC]=4,
        [L7_STUN]=1, [L7_SSH]=2, [L7_BITTORRENT]=7, [L7_SIP]=0,
        [L7_HTTP2]=3, [L7_MQTT]=2, [L7_RTSP]=4, [L7_NTP]=0, [L7_RDP]=1,
        [L7_DTLS]=4, [L7_TURN]=1, [L7_WEBSOCKET]=2, [L7_SMB]=6,
        [L7_RTCP]=1, [L7_RTP]=1, [L7_BT_DHT]=7, [L7_BT_TRACKER]=7
    };
    const char *host=l->proto!=L7_DNS && *l->host ? l->host : NULL;
    struct oaf_query query={k->proto,k->sport,k->dport,host,*l->uri?l->uri:NULL,buf,len,1};
    struct oaf_hit h={0};
    const char *label=l7_name(l->proto);
    unsigned q=defaults[l->proto], method=l->proto ? PROTOCOL : UNKNOWN;
    struct moment clock={-1,0};
    const struct rule *r=NULL;
    struct reason why={.proto=l->proto,.ech=!!(l->flags&L7_F_ECH)};
    if (l->flags&L7_F_ECH) st.ech++;
    if (host && (r=custom(active,k,host))) {
        q=r->q; label=r->label; method=CUSTOM_HOST; goto found;
    }
    if (oaf_match(active->db,&query,&h)) {
        method=h.kind==OAF_DOMAIN ? DOMAIN : SIGNATURE; goto from_db;
    }
    if (partial==TCP_MORE) return AN_WAIT;
    /* DNS inference never changes the constraints of an OAF signature.
     * Never infer an ECH target, a DNS query's application, or overrule a visible host. */
    if (!host && len && active->dns && !(l->flags&(L7_F_ECH|L7_F_LITERAL)) &&
        (l->proto==L7_QUIC || l->proto==L7_TLS || l->proto==L7_HTTP ||
         (l->proto==L7_NONE && k->proto==17 && (k->dport==443 || k->dport==80)))) {
        const char *hint=hint_lookup(k->src,k->dst,now);
        if (hint) {
            if ((r=custom(active,k,hint))) {
                q=r->q; label=r->label; method=HINT; goto found;
            }
            if (oaf_match_domain(active->db,hint,&h)) { method=HINT; goto from_db; }
        }
    }
    if ((r=custom(active,k,NULL))) {
        q=r->q; label=r->label; method=CUSTOM_PORT; goto found;
    }
    query.skip_ports=0;
    if (oaf_match(active->db,&query,&h)) { method=PORT; goto from_db; }
    if (partial==RTP_PROBE) return AN_WAIT;
    goto found;
from_db:
    label=h.name && *h.name ? h.name : oaf_category(h.category);
    q=h.queue;
found:
    if (unicast_mac(source_mac)) st.mac_present++;
    why.base=q;
    if (h.kind) {
        why.origin=DB_RULE;
        why.rule=h.rule_id;
    } else if (r) {
        why.origin=USER_RULE;
        why.rule=(uint16_t)(r-active->rules+1);
    }
    for (unsigned i=0;i<active->nm;i++) {
        const struct mapping *m=active->maps+i;
        if (match_map(m,k,l,&h,method,&clock)) {
            q=m->q;
            why.section=m->section;
            why.ordinal=m->ordinal;
            if (m->family==SOURCE_MAC) st.mac_hits++;
            map_hits[i]++;
            st.overrides++;
            break;
        }
    }
    if (method==HINT) st.hints++;
    if (!method) st.unknown++;
    st.decisions++; st.queue[q]++; st.methods[method]++; st.proto[l->proto]++;
    record(k,label,h.app_id,h.category,method,q,now,why);
    return AN_CLASS|q;
}
void json_string(FILE *f,const char *s)
{
    fputc('"',f);
    for (;*s;s++) {
        unsigned c=(unsigned char)*s;
        /* Labels contain no controls. Keep their worst-case expansion
         * at 2x so 4096 full association records always fit in 1 MiB. */
        if (c<32) fprintf(f,"\\u%04x",c);
        else {
            if (c=='"' || c=='\\') fputc('\\',f);
            fputc(c,f);
        }
    }
    fputc('"',f);
}
void db_report(FILE *f,const struct oaf_db *db)
{
    const struct oaf_info *d=db?oaf_info(db):NULL;
    if (!d) { fputs("null",f); return; }
    fprintf(f,"{\"version\":%u,\"apps\":%u,\"rules\":%u,\"domains\":%u,"
              "\"signatures\":%u,\"bytes\":%u,\"crc32\":%u,\"queues\":[",
            d->version,d->apps,d->rules,d->domains,d->signatures,d->bytes,d->crc32);
    for (int i=0;i<8;i++) fprintf(f,"%s%u",i?",":"",d->queues[i]);
    fputs("]}",f);
}
static int rank(const void *a,const void *b)
{
    const struct row *x=*(const struct row *const *)a;
    const struct row *y=*(const struct row *const *)b;
    return (x->flows<y->flows)-(x->flows>y->flows);
}
static void write_row(FILE *f,const struct row *r,uint64_t hits,uint64_t inferred)
{
    fprintf(f,"{\"id\":%u,\"category\":%u,\"method\":%u,\"q\":%u,\"flows\":%llu,\"name\":",
            r->id,r->category,r->method,r->q,(unsigned long long)hits);
    json_string(f,r->label);
    if (inferred) fprintf(f,",\"inferred\":%llu",(unsigned long long)inferred);
    fputc('}',f);
}
void classifier_report(FILE *f)
{
    if (active->timed) sync_timezone();
#define COUNT(x) fprintf(f,"\"" #x "\":%llu,",(unsigned long long)st.x)
    COUNT(inputs); COUNT(decisions); COUNT(pending); COUNT(truncated); COUNT(retransmits);
    COUNT(gaps); COUNT(conflicts); COUNT(evictions); COUNT(expired); COUNT(hints);
    COUNT(dns_packets); COUNT(malformed); COUNT(lost);
    COUNT(verdict_gone); COUNT(netlink_overrun); COUNT(ech); COUNT(unknown);
    COUNT(limited); COUNT(overrides); COUNT(mac_present); COUNT(mac_hits);
    COUNT(media_wait); COUNT(media_matched); COUNT(media_miss); COUNT(media_busy);
    COUNT(media_replies); COUNT(media_reverse); COUNT(media_limit); COUNT(media_recovered);
    COUNT(linked); COUNT(link_evictions); COUNT(no_ct); COUNT(reused);
#undef COUNT
    fputs("\"map_hits\":[",f);
    for (unsigned i=0;i<active->nm;i++)
        fprintf(f,"%s%llu",i?",":"",(unsigned long long)map_hits[i]);
    fputs("],\"protocols\":{",f);
    for (int i=0;i<L7_COUNT;i++)
        fprintf(f,"%s\"%s\":%llu",i?",":"",l7_name((enum l7_proto)i),
                (unsigned long long)st.proto[i]);
    fputs("},\"queue\":[",f);
    for (int i=0;i<8;i++) fprintf(f,"%s%llu",i?",":"",(unsigned long long)st.queue[i]);
    fputs("],\"methods\":[",f);
    for (int i=0;i<8;i++) fprintf(f,"%s%llu",i?",":"",(unsigned long long)st.methods[i]);
    fputs("],\"db\":",f); db_report(f,active->db);
    fprintf(f,",\"profile_clients\":%u,\"profile_used\":%u,\"profile_limit\":%u",
            num_clients,num_samples,PROFILE_SLOTS);
    fputs(",\"apps\":[",f);
    static const struct row *order[4096];
    for (unsigned i=0;i<rows;i++) order[i]=top+i;
    qsort(order,rows,sizeof(order[0]),rank);
    for (unsigned i=0;i<rows && i<48;i++) {
        if (i) fputc(',',f);
        write_row(f,order[i],order[i]->flows,0);
    }
    fprintf(f,"],\"omitted\":%llu,\"profiles\":{",(unsigned long long)omitted);
    for (unsigned i=0;i<num_clients;i++) {
        struct client *c=clients+i;
        char address[INET6_ADDRSTRLEN];
        int v4=!memcmp(c->ip,mapped,12);
        inet_ntop(v4?AF_INET:AF_INET6,c->ip+(v4?12:0),address,sizeof(address));
        fprintf(f,"%s\"%s\":[",i?",":"",address);
        for (unsigned j=0;j<c->size;j++) {
            if (j) fputc(',',f);
            const struct sample *e=samples+c->leaders[j]-1;
            write_row(f,top+e->row-1,e->hits,e->inferred);
        }
        fputc(']',f);
    }
    fputc('}',f);
}
