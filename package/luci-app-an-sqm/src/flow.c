/* SPDX-License-Identifier: GPL-2.0-only */
/* Inspect bounded client-side prefixes, never hold a packet awaiting its peer. */
#include <string.h>
#include <stdint.h>
#include "engine.h"

#define BUCKETS 256u
#define WAYS 4u
#define INSPECT_PACKETS 10u
#define MAX_MS 2500u
#define SYN 2u
#define FIN_RST 5u

static uint16_t be16(const unsigned char *p) { return (p[0]<<8) | p[1]; }
static uint32_t be32(const unsigned char *p) { return ((uint32_t)be16(p)<<16) | be16(p+2); }

int packet_read(const unsigned char *p, size_t n, struct packet *a)
{
    size_t off, total, l4;
    uint8_t proto;
    memset(a,0,sizeof(*a));
    if (n<20) return 0;
    if ((p[0]>>4)==4) {
        off=(p[0]&15)*4u;
        total=be16(p+2);
        if (off<20 || off>n || off>total || (be16(p+6)&0x3fff)) return 0;
        a->key.src[10]=a->key.src[11]=a->key.dst[10]=a->key.dst[11]=255;
        memcpy(a->key.src+12,p+12,4);
        memcpy(a->key.dst+12,p+16,4);
        proto=p[9];
    } else if ((p[0]>>4)==6) {
        if (n<40) return 0;
        off=40; total=40+be16(p+4); proto=p[6];
        memcpy(a->key.src,p+8,16); memcpy(a->key.dst,p+24,16);
        for (unsigned i=0;i<6 && (proto==0 || proto==43 || proto==60 || proto==44);i++) {
            if (off+8>n || off+8>total) return 0;
            if (proto==44 && (be16(p+off+2)&0xfff9)) return 0;
            size_t next=proto==44?8:(p[off+1]+1)*8u;
            proto=p[off]; off+=next;
        }
    } else return 0;
    a->key.proto=proto;
    if (total>n) a->truncated=1; else n=total;
    if (n<off+8) return 0;
    const uint8_t *h=p+off;
    if (proto==6) {
        if (n<off+20) return 0;
        l4=(h[12]>>4)*4u;
        if (l4<20 || n<off+l4) return 0;
        a->seq=be32(h+4); a->flags=h[13];
    } else if (proto==17) {
        l4=8;
        size_t udp=be16(h+4);
        if (udp<8 || udp>total-off) return 0;
        if (off+udp<n) n=off+udp;
    } else return 0;
    a->key.sport=be16(h); a->key.dport=be16(h+2);
    a->data=h+l4; a->len=n-off-l4;
    return 1;
}

/* Four ways bound the work per packet. At most 1024 * 8192 application bytes.
 * Sequence numbers are relative to the SYN (including wraparound). A bitmap
 * permits bounded reordering. Conflicting overlaps never assert an L7 hit. */
struct stream {
    struct flow_key key;
    uint32_t start, result, ctid;
    uint64_t born, last;
    unsigned used, contiguous, end, attempts;
    uint8_t lan_mac[6];
    uint8_t prefix[L7_MAX_BYTES], seen[L7_MAX_BYTES/8];
};
static struct stream cache[BUCKETS][WAYS];

/* Once a verdict has been sent, conntrack normally handles that flow.
 * Its cached result is useful for packets already in flight, but a live
 * partial prefix cannot be recovered after eviction. Prefer keeping it. */
static unsigned keep_priority(const struct stream *s, uint64_t now)
{
    if (!s->used || now-s->last>10000) return 0;
    return s->result || now-s->born>=MAX_MS ? 1 : 2;
}

static uint32_t pending(void);

/* RTP has no unambiguous magic. Require three consecutive same-direction
 * sequence numbers, a stable SSRC and type, and plausible clock movement.
 * Keep only header fields. Collisions do not evict a pending candidate or
 * start an unbounded wait. A verdict never blocks delivery of the packet. */
#define MEDIA_SLOTS 512u
#define MEDIA_WINDOW_MS 350u
#define MEDIA_MAX_REPLIES 6u
#define MEDIA_MAX_REQUESTS 5u
struct track {
    uint32_t ssrc, timestamp;
    uint16_t seq;
    uint8_t type, samples, moved, recovered;
};
struct media {
    struct flow_key key;
    uint64_t born;
    struct track up, down;
    uint8_t replies, requests;
    uint32_t ctid;
    uint8_t lan_mac[6];
};
static struct media candidates[MEDIA_SLOTS];

/* Several datagrams may be queued before the first verdict reaches
 * nftables. Keep a bounded, payload-free copy of the final decision
 * for that short interval. Only reuse a result with an exact CT ID
 * AND original five-tuple match. Never extend the lifetime on a hit. */
#define BURST_BUCKETS 256u
#define BURST_MS 1000u
struct burst {
    struct flow_key key;
    uint32_t ctid, verdict;
    uint64_t ms;
};
static struct burst bursts[BURST_BUCKETS][WAYS];
static int same_key(const struct flow_key *a,const struct flow_key *b)
{
    return !memcmp(a,b,offsetof(struct flow_key,proto)+1);
}
static uint32_t queued(const struct flow_key *key,uint64_t now,struct burst **slot)
{
    uint32_t id=classifier_id();
    *slot=NULL;
    if (!id) return 0;
    struct burst *set=bursts[(id^(id>>16))%BURST_BUCKETS];
    *slot=set;
    for (unsigned i=0;i<WAYS;i++) {
        struct burst *b=set+i;
        if (b->ctid==id && same_key(&b->key,key)) {
            if (now-b->ms<=BURST_MS) { st.reused++; return b->verdict; }
            *slot=b;
            break;
        }
        if (!b->ctid || b->ms<(*slot)->ms) *slot=b;
    }
    return 0;
}
static uint32_t remember(struct burst *slot,const struct flow_key *key,uint64_t now,uint32_t v)
{
    if (slot && v!=AN_WAIT)
        *slot=(struct burst){.key=*key,.ctid=classifier_id(),.verdict=v,.ms=now};
    return v;
}

static int media_header(const struct packet *p)
{
    const uint8_t *h=p->data;
    size_t len=p->len;
    if (p->truncated || p->key.sport<1024 || p->key.dport<1024 ||
        len<13 || len>L7_MAX_BYTES || (h[0]&0xc0)!=0x80 || !be32(h+8))
        return 0;
    unsigned pt=h[1]&127u;
    if (!(pt>=96 || !pt || (pt>=3 && pt<=18) || pt==25 || pt==26 ||
          pt==28 || (pt>=31 && pt<=34))) return 0;
    size_t pos=12u+4u*(h[0]&15u);
    if (pos>=len) return 0;
    if (h[0]&0x10) {
        if (len-pos<4) return 0;
        pos+=4u+4u*be16(h+pos+2);
        if (pos>=len) return 0;
    }
    if ((h[0]&0x20) && (!h[len-1] || h[len-1]>=len-pos)) return 0;
    return 1;
}
static struct media *media_slot(const struct flow_key *key)
{
    unsigned hash=key->sport*33u+key->dport;
    for (int i=0;i<16;i++)
        hash=(hash*33u+key->src[i])*33u+key->dst[i];
    /* Preserve the fixed memory budget. An unrelated candidate in the
     * same set cannot evict an active probe. Prefer an empty slot, then
     * the oldest candidate, which udp_decide checks for expiry. */
    struct media *set=&candidates[((hash^(hash>>16))%(MEDIA_SLOTS/WAYS))*WAYS];
    struct media *slot=set;
    for (unsigned i=0;i<WAYS;i++) {
        struct media *m=set+i;
        if (m->up.samples && same_key(&m->key,key)) return m;
        if (!m->up.samples || (slot->up.samples && m->born<slot->born)) slot=m;
    }
    return slot;
}

/* Call only after exact tuple and CT matching. NFQUEUE may omit
 * hardware metadata on later packets of a stream. A fresh LAN address
 * always wins; reply context never contains a WAN address. */
static void client_mac(uint32_t ctid,uint8_t saved[6])
{
    static const uint8_t empty[6];
    if (!ctid || ctid!=classifier_id()) return;
    if (memcmp(classifier_mac(),empty,6))
        memcpy(saved,classifier_mac(),6);
    else
        classifier_context(ctid,saved);
}

static int media_same(struct media *m,const struct flow_key *key)
{
    if (!m->up.samples || !same_key(&m->key,key)) return 0;
    if (m->ctid==classifier_id()) return 1;
    m->up.samples=0;
    st.media_miss++;
    return 0;
}

static struct track first_sample(const uint8_t *h)
{
    return (struct track){.ssrc=be32(h+8),.timestamp=be32(h+4),.seq=be16(h+2),
                          .type=h[1]&127u,.samples=1};
}

static int advance(struct track *t,const uint8_t *h)
{
    if (t->ssrc!=be32(h+8) || t->type!=(h[1]&127u) ||
        (uint16_t)(t->seq+1)!=be16(h+2) || be32(h+4)-t->timestamp>90000u)
        return 0;
    t->seq=be16(h+2);
    t->moved|=t->timestamp!=be32(h+4);
    t->timestamp=be32(h+4);
    t->samples++;
    return 1;
}

/* An identified call may duplicate or reorder its first packets.
 * Ignore exact repeats/late datagrams and restart the three-packet
 * sequence after a small loss. Never count a gap as positive evidence.
 * A different sender, type or implausible clock ends the probe. */
static int resync(struct track *t,const uint8_t *h)
{
    uint16_t seq=be16(h+2);
    uint32_t ts=be32(h+4);
    if (t->ssrc!=be32(h+8) || t->type!=(h[1]&127u)) return 0;
    if (seq==t->seq) return ts==t->timestamp;
    if ((uint16_t)(t->seq-seq)<=2) return t->timestamp-ts<=90000u;
    if ((uint16_t)(seq-t->seq)<=3 && ts-t->timestamp<=90000u) {
        *t=first_sample(h);
        return 1;
    }
    return 0;
}

/* An outbound probe followed exclusively by downloads must never keep
 * the whole stream on the slow path. Only unclassified UDP replies enter
 * this function, after reverse NAT. Never interpret server data as client
 * signatures, or combine the two sequence spaces. */
uint32_t engine_reply(const struct packet *p,uint64_t now)
{
    struct flow_key key={.sport=p->key.dport,.dport=p->key.sport,.proto=p->key.proto};
    struct l7_info info={0};
    st.inputs++;
    if (p->key.proto!=17) { st.malformed++; return AN_PARSE_FALLBACK; }
    if (p->truncated) st.truncated++;
    memcpy(key.src,p->key.dst,sizeof(key.src));
    memcpy(key.dst,p->key.src,sizeof(key.dst));
    struct burst *slot;
    uint32_t final=queued(&key,now,&slot);
    if (final) return final;
    struct media *m=media_slot(&key);
    st.media_replies++;
    if (media_same(m,&key)) {
        /* End RTP probing at 350 ms. A late first reply may still need
         * the original terminal policy within the candidate lifetime. */
        if (now-m->born<=10000) client_mac(m->ctid,m->lan_mac);
        if (now-m->born<=MEDIA_WINDOW_MS) {
            struct track *t=&m->down;
            if (!media_header(p)) t->samples=0;
            else if (!t->samples) *t=first_sample(p->data);
            else if (!advance(t,p->data)) {
                if (m->ctid && resync(t,p->data)) t->recovered=1;
                else *t=first_sample(p->data);
            }
            if (t->samples>=3 && t->moved) {
                info.proto=L7_RTP;
                st.media_matched++;
                st.media_reverse++;
                if (t->recovered) st.media_recovered++;
            } else if (++m->replies<MEDIA_MAX_REPLIES) {
                return pending();
            }
        }
        if (!info.proto) { st.media_limit++; st.media_miss++; }
        m->up.samples=0;
    }
    /* A service restart or rule reload may have dropped the candidate.
     * Use current LAN policy and the original destination port only. */
    return remember(slot,&key,now,classify(&key,NULL,0,&info,COMPLETE,now));
}

static uint32_t udp_decide(const struct packet *p,uint64_t now,struct l7_info *l)
{
    const uint8_t *h=p->data;
    struct media *m=media_slot(&p->key);
    int possible=l->proto==L7_NONE && media_header(p);
    int same=media_same(m,&p->key);
    if (same && now-m->born<=10000) client_mac(m->ctid,m->lan_mac);
    if (m->up.samples && now-m->born>MEDIA_WINDOW_MS) {
        m->up.samples=0;
        st.media_miss++;
    }
    if (same && !m->up.samples)
        return classify(&p->key,h,p->truncated ? 0 : p->len,l,COMPLETE,now);
    if (same) {
        if (possible) {
            /* A later client datagram may contain the first explicit
             * application signature. Check it before confirming RTP. */
            uint32_t verdict=classify(&p->key,h,p->len,l,RTP_PROBE,now);
            if (verdict!=AN_WAIT) {
                m->up.samples=0;
                return verdict;
            }
        }
        m->requests++;
        if (possible) {
            int next=advance(&m->up,h);
            if (next && m->up.samples>=3 && m->up.moved) {
                l->proto=L7_RTP;
                st.media_matched++;
                if (m->up.recovered) st.media_recovered++;
            } else if (m->requests<MEDIA_MAX_REQUESTS &&
                       (next ? (m->up.samples<3 || m->ctid) :
                               (m->ctid && resync(&m->up,h)))) {
                /* Fragments of one video frame share a timestamp. Stay
                 * within the same 5/6-packet window and require a new
                 * timestamp even when more than three packets arrive. */
                if (!next) m->up.recovered=1;
                st.media_wait++;
                return pending();
            }
        }
        if (l->proto!=L7_RTP) st.media_miss++;
        m->up.samples=0;
    } else if (possible) {
        if (!m->up.samples) {
            /* Explicit policy and database evidence on the first datagram
             * must not be replaced by a later media heuristic. */
            uint32_t verdict=classify(&p->key,h,p->len,l,RTP_PROBE,now);
            if (verdict!=AN_WAIT) return verdict;
            *m=(struct media){.key=p->key,.born=now,.up=first_sample(h),.requests=1,.ctid=classifier_id()};
            if (m->ctid) memcpy(m->lan_mac,classifier_mac(),6);
            st.media_wait++;
            return pending();
        }
        st.media_busy++;
    }
    return classify(&p->key,h,p->truncated ? 0 : p->len,l,COMPLETE,now);
}
void flows_clear(void)
{
    memset(cache,0,sizeof(cache));
    memset(candidates,0,sizeof(candidates));
    memset(bursts,0,sizeof(bursts));
}
void flows_expire(uint64_t now)
{
    for (unsigned i=0;i<BURST_BUCKETS;i++)
        for (unsigned j=0;j<WAYS;j++) {
            struct burst *b=&bursts[i][j];
            if (b->ctid && now-b->ms>BURST_MS) memset(b,0,sizeof(*b));
        }
    for (unsigned i=0;i<MEDIA_SLOTS;i++) {
        if (candidates[i].up.samples && now-candidates[i].born>10000) {
            candidates[i].up.samples=0;
            st.media_miss++;
        }
    }
    for (unsigned i=0;i<BUCKETS;i++)
        for (unsigned j=0;j<WAYS;j++) {
            struct stream *s=&cache[i][j];
            if (!s->used || now-s->last<=10000) continue;
            if (!s->result && s->end) memset(s->prefix,0,s->end);
            st.expired++;
            s->used=0;
        }
}
static struct stream *get_stream(const struct packet *p, uint64_t now)
{
    uint32_t hash=2166136261u;
    const uint8_t *b=(const uint8_t *)&p->key;
    for (size_t i=0;i<offsetof(struct flow_key,proto)+1;i++) hash=(hash^b[i])*16777619u;
    struct stream *set=cache[(hash^(hash>>16))%BUCKETS], *s=set;
    unsigned best=3;
    uint32_t start=p->seq+!!(p->flags&SYN);
    for (unsigned i=0;i<WAYS;i++) {
        struct stream *e=&set[i];
        if (e->used && same_key(&e->key,&p->key)) {
            /* TCP Fast Open can decide on the very first SYN. A repeated
             * SYN with the same confirmed connection and ISN must keep
             * that decision even if it now carries no data. Without a
             * conntrack ID, err on the side of a fresh classification. */
            int restart=(p->flags&SYN) &&
                        (e->start!=start || (e->result && !e->ctid));
            if (e->ctid!=classifier_id() || now-e->last>10000 || restart) {
                if (now-e->last>10000) st.expired++;
                e->used=0;
            } else { e->last=now; return e; }
            s=e; break;
        }
        unsigned score=keep_priority(e,now);
        if (score<best || (score==best && e->last<s->last)) {
            s=e;
            best=score;
        }
    }
    if (s->used && !s->result && now-s->last<10000) st.evictions++;
    if (s->end && !s->result) memset(s->prefix,0,s->end);
    memset(s->seen,0,sizeof(s->seen));
    s->used=1; s->key=p->key; s->born=s->last=now; s->start=start;
    s->ctid=classifier_id();
    memset(s->lan_mac,0,sizeof(s->lan_mac));
    s->attempts=s->contiguous=s->end=s->result=0;
    return s;
}
static uint32_t pending(void) { st.pending++; return AN_WAIT; }
static uint32_t decide(struct stream *s, const uint8_t *data, size_t len,
                       const struct l7_info *l7, int more, uint64_t now)
{
    uint32_t v=classify(&s->key,data,len,l7,more,now);
    if (v==AN_WAIT) return pending();
    s->result=v;
    if (s->end) memset(s->prefix,0,s->end);
    return v;
}
uint32_t engine_packet(const struct packet *p, uint64_t now)
{
    struct l7_info info={0};
    st.inputs++;
    if (p->truncated) st.truncated++;
    if (p->key.proto==17) {
        struct burst *slot;
        uint32_t final=queued(&p->key,now,&slot);
        if (final) return final;
        if (!p->truncated)
            l7_parse(p->data,p->len,17,&info);
        if ((info.proto==L7_NTP && p->key.dport!=123) ||
            (info.proto==L7_DNS && p->key.dport!=53)) memset(&info,0,sizeof(info));
        return remember(slot,&p->key,now,udp_decide(p,now,&info));
    }
    struct stream *s=get_stream(p,now);
    if (s->result) { st.reused++; return s->result; }
    client_mac(s->ctid,s->lan_mac);
    s->attempts++;
    int limit=s->attempts>=INSPECT_PACKETS || now-s->born>=MAX_MS ||
              (p->flags&FIN_RST) || p->truncated;
    if (!p->len && !limit) return pending();
    if (p->len) {
        uint32_t rel=p->seq+!!(p->flags&SYN)-s->start;
        if (rel>=L7_MAX_BYTES) {
            st.gaps++; limit=1;
        } else {
            size_t take=p->len;
            if (take>L7_MAX_BYTES-rel) { take=L7_MAX_BYTES-rel; limit=1; }
            if (rel>s->contiguous) st.gaps++;
            int duplicate=0;
            for (unsigned i=0;i<take;i++) {
                unsigned pos=rel+i, mask=1u<<(pos%8);
                uint8_t *slot=s->seen+pos/8;
                if (*slot&mask) {
                    if (s->prefix[pos]!=p->data[i]) {
                        st.conflicts++;
                        return decide(s,NULL,0,&info,0,now);
                    }
                    duplicate=1;
                } else {
                    *slot|=mask; s->prefix[pos]=p->data[i];
                }
            }
            if (duplicate) st.retransmits++;
            if (rel+take>s->end) s->end=(unsigned)(rel+take);
            while (s->contiguous<s->end &&
                   (s->seen[s->contiguous/8]&(1u<<(s->contiguous%8))))
                s->contiguous++;
        }
    }
    if (s->contiguous>=L7_MAX_BYTES) limit=1;
    if (limit) st.limited++;
    enum l7_status rc=s->contiguous ? l7_parse(s->prefix,s->contiguous,6,&info) : L7_MORE;
    if (rc!=L7_FOUND || (info.proto==L7_DNS && p->key.dport!=53))
        memset(&info,0,sizeof(info));
    /* A generic leading-byte predicate must not win solely because a TLS
     * or HTTP header was split. Complete known prefixes and fill gaps first.
     * For unframed binary traffic retain early positive signature matching. */
    if (!limit && (s->contiguous<s->end ||
        (rc==L7_MORE && (!s->contiguous || s->prefix[0]>=32 ||
                          s->prefix[0]==22 || p->key.dport==53))))
        return pending();
    int more=!limit && (rc==L7_MORE || (rc==L7_UNKNOWN && s->contiguous<512));
    return decide(s,s->prefix,s->contiguous,&info,more,now);
}
