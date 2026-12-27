#include "repair.h"
#include "report.h"
#include "stream.h"
#include "check.h"
#include "output.h"
#include "version.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dirent.h>
#include <sys/stat.h>
#include <ctype.h>
#include <strings.h>

static void *xm(size_t n){ void*p=malloc(n?n:1); if(!p) udf_error("Out of memory."); return p; }

static int ends_with_ci(const char *s, const char *suf) {
    size_t ls=strlen(s), lu=strlen(suf);
    if (lu>ls) return 0;
    return strcasecmp(s+ls-lu, suf)==0;
}

static DirEntry *find_entry(DirList *dl, const char *name) {
    for (size_t i=0;i<dl->count;i++) if (strcasecmp(dl->items[i].name,name)==0) return &dl->items[i];
    return NULL;
}

static Node *load_m2ts(Udf *u, DirList *streamdir, const char *stem) {
    char name[256]; snprintf(name,sizeof(name),"%s.M2TS",stem);
    DirEntry *e = find_entry(streamdir, name);
    if (!e) return NULL;
    return udf_load(u, e->ref, e->lbn, e->name);
}

int run_undo(const char *path) { return image_undo(path); }

/* ------------------------------------------------------------------ */
/* Collections                                                         */
/* ------------------------------------------------------------------ */

typedef struct { char **items; size_t count,cap; } StrArr;
typedef struct { char base[64]; char dep[64]; } Pair;
typedef struct { Pair *items; size_t count,cap; } PairArr;
typedef struct { char stem[64]; Clpi c; } ClpiEntry;
typedef struct { ClpiEntry *items; size_t count,cap; } ClpiArr;
typedef struct { Extent *items; size_t count,cap; } ExtArr;

static void sa_push(StrArr *a,const char *s){
    if(a->count==a->cap){a->cap=a->cap?a->cap*2:16; a->items=realloc(a->items,a->cap*sizeof(char*)); if(!a->items)udf_error("Out of memory.");}
    a->items[a->count++]=strdup(s);
}
static void pair_add(PairArr *a,const char *b,const char *d){
    for(size_t i=0;i<a->count;i++)
        if(strcasecmp(a->items[i].base,b)==0 && strcasecmp(a->items[i].dep,d)==0) return;
    if(a->count==a->cap){a->cap=a->cap?a->cap*2:16; a->items=realloc(a->items,a->cap*sizeof(Pair)); if(!a->items)udf_error("Out of memory.");}
    strcpy(a->items[a->count].base,b); strcpy(a->items[a->count].dep,d); a->count++;
}
static Clpi *clpi_find(ClpiArr *a,const char *stem){
    for(size_t i=0;i<a->count;i++) if(strcasecmp(a->items[i].stem,stem)==0) return &a->items[i].c;
    return NULL;
}
static void ea_push(ExtArr *a,Extent e){
    if(a->count==a->cap){a->cap=a->cap?a->cap*2:16; a->items=realloc(a->items,a->cap*sizeof(Extent)); if(!a->items)udf_error("Out of memory.");}
    a->items[a->count++]=e;
}

/* Like ea_push, but joins extents that touch on the disc. */
static void ea_append(ExtArr *a,Extent e){
    if(a->count){
        Extent *p=&a->items[a->count-1];
        if(p->ref==e.ref && p->len%BS==0 && p->lbn+p->len/BS==e.lbn && p->len+e.len<=MAX_EXT){ p->len+=e.len; return; }
    }
    ea_push(a,e);
}

static ExtArr slice_extents(Extent *ex,size_t ex_count,uint64_t off,uint64_t length){
    ExtArr out; memset(&out,0,sizeof(out));
    uint64_t pos=0,end=off+length;
    for(size_t i=0;i<ex_count;i++){
        uint64_t s=(off>pos)?off:pos;
        uint64_t e=(end<pos+ex[i].len)?end:pos+ex[i].len;
        if(s<e){
            if((s-pos)%BS) udf_error("Chunk boundary is not block aligned.");
            Extent ne; ne.ref=ex[i].ref; ne.lbn=ex[i].lbn+(uint32_t)((s-pos)/BS); ne.len=e-s;
            ea_push(&out,ne);
        }
        pos+=ex[i].len;
        if(pos>=end) break;
    }
    uint64_t tot=0; for(size_t i=0;i<out.count;i++) tot+=out.items[i].len;
    if(tot!=length) udf_error("Source file is shorter than the layout requires.");
    return out;
}

static void stem_of_name(const char *name,char *out,size_t outsize){
    size_t i=0; while(name[i] && name[i]!='.' && i+1<outsize){ out[i]=name[i]; i++; }
    out[i]=0;
}

static int node_ok(Udf *u,Node *n,uint64_t expected){
    if(!n || n->info!=expected) return 0;
    size_t ec; Extent *ex=extents_of(u,n,&ec);
    if(!ex) return 0;
    uint64_t total=0; for(size_t i=0;i<ec;i++) total+=ex[i].len;
    free(ex);
    RunList r;
    int ok=total==expected && runs_of(u,n,&r);
    if(ok) runs_free(&r);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Interleaving layout                                                 */
/* ------------------------------------------------------------------ */

typedef struct { char key; int idx; uint64_t size; uint64_t spos, vpos; } Chunk; /* positions in bytes */
typedef struct { Chunk *items; size_t count; } Layout;

/* Chunks alternate; if one view has more chunks, the rest follow at the end. */
static Layout interleave_layout(const uint64_t *cB,int nB,const uint64_t *cD,int nD,const char *order){
    if(nB<=0||nD<=0) udf_error("Empty CLPI interleaving table.");
    Layout l; l.count=0; l.items=xm(((size_t)nB+(size_t)nD)*sizeof(Chunk));
    uint64_t s=0,vB=0,vD=0;
    for(int i=0;i<nB||i<nD;i++){
        for(int o=0;o<2;o++){
            int isB=order[o]=='B';
            if(i>=(isB?nB:nD)) continue;
            Chunk *c=&l.items[l.count++];
            uint64_t *v=isB?&vB:&vD;
            c->key=order[o]; c->idx=i; c->size=isB?cB[i]:cD[i];
            c->spos=s; c->vpos=*v; s+=c->size; *v+=c->size;
        }
    }
    return l;
}

/* Only these asymmetric tables have a known order for the leftover chunks. */
static int layout_known(int nB,int nD){ return nB==nD || nB==1 || nD==1; }

static uint64_t sectors(uint64_t bytes){ return (bytes+BS-1)/BS; }

/* ------------------------------------------------------------------ */
/* Comparing the SSIF with its view files                              */
/* ------------------------------------------------------------------ */

typedef struct { Chunk c; ChunkState state; } Diff;
typedef struct { char order[3]; Diff *diffs; size_t count; size_t shared_b,shared_d; } Compare;

static void compare_free(Compare *c){ free(c->diffs); memset(c,0,sizeof(*c)); }

/* Chunks of the SSIF that do not use the same sectors as the view files. */
static Compare compare_sectors(const RunList *S,const RunList *B,const RunList *D,
                               const uint64_t *cB,int nB,const uint64_t *cD,int nD,const char *order){
    Compare r; memset(&r,0,sizeof(r));
    strcpy(r.order,order);
    Layout l=interleave_layout(cB,nB,cD,nD,order);
    r.diffs=xm(l.count*sizeof(Diff));
    for(size_t i=0;i<l.count;i++){
        Chunk *c=&l.items[i];
        RunList a=runs_slice(S,c->spos/BS,sectors(c->size));
        RunList b=runs_slice(c->key=='B'?B:D,c->vpos/BS,sectors(c->size));
        if(runs_equal(&a,&b)){ if(c->key=='B') r.shared_b++; else r.shared_d++; }
        else { r.diffs[r.count].c=*c; r.diffs[r.count++].state=CHUNK_SAME; }
        runs_free(&a); runs_free(&b);
    }
    free(l.items);
    return r;
}

/* Sorted unique sample indexes: {0,1,2,n/2,n-3,n-2,n-1} within range. */
static size_t sample_idx(size_t n,size_t *out){
    long long cand[7]={0,1,2,(long long)(n/2),(long long)n-3,(long long)n-2,(long long)n-1};
    size_t count=0;
    for(int i=0;i<7;i++){
        if(cand[i]<0 || (unsigned long long)cand[i]>=n) continue;
        size_t v=(size_t)cand[i];
        int dup=0; for(size_t j=0;j<count;j++) if(out[j]==v){dup=1;break;}
        if(!dup) out[count++]=v;
    }
    return count;
}

/* Does the SSIF hold base and dependent stream data where `order` puts it?
   1 = yes, -1 = no, 0 = cannot tell. */
static int check_order(Image *img,const RunList *S,const uint64_t *cB,int nB,const uint64_t *cD,int nD,const char *order){
    Layout l=interleave_layout(cB,nB,cD,nD,order);
    size_t idx[7]; size_t ni=sample_idx((size_t)(nB>nD?nB:nD),idx);
    int seenB=0,seenD=0,wrong=0;
    for(size_t i=0;i<l.count && !wrong;i++){
        Chunk *c=&l.items[i];
        int wanted=0; for(size_t j=0;j<ni;j++) if(idx[j]==(size_t)c->idx) wanted=1;
        if(!wanted) continue;
        char v=stream_view_at(img,S,c->spos/BS,c->size/BS);
        if(!v) continue;
        if(v!=c->key) wrong=1;
        else if(v=='B') seenB=1;
        else seenD=1;
    }
    free(l.items);
    return wrong?-1:(seenB&&seenD);
}

static ExtArr build_ssif_from_views(Extent *exB,size_t exB_count,Extent *exD,size_t exD_count,const uint64_t *cB,int nB,const uint64_t *cD,int nD,const char *order){
    ExtArr out; memset(&out,0,sizeof(out));
    Layout l=interleave_layout(cB,nB,cD,nD,order);
    for(size_t k=0;k<l.count;k++){
        Chunk *c=&l.items[k];
        ExtArr v=c->key=='B'?slice_extents(exB,exB_count,c->vpos,c->size):slice_extents(exD,exD_count,c->vpos,c->size);
        for(size_t j=0;j<v.count;j++) ea_append(&out,v.items[j]);
        free(v.items);
    }
    free(l.items);
    return out;
}

/* Extents of one view, one or more per chunk, cut out of the SSIF. */
static ExtArr build_view_from_ssif(Extent *exS,size_t exS_count,const Layout *l,char key){
    ExtArr out; memset(&out,0,sizeof(out));
    for(size_t k=0;k<l->count;k++){
        if(l->items[k].key!=key) continue;
        ExtArr v=slice_extents(exS,exS_count,l->items[k].spos,l->items[k].size);
        for(size_t j=0;j<v.count;j++) ea_push(&out,v.items[j]);
        free(v.items);
    }
    return out;
}

static int ssif_alignment_ok(Extent *exS,size_t exS_count,const Layout *l){
    uint64_t off=0; size_t c=0;
    for(size_t i=0;i+1<exS_count;i++){
        off+=exS[i].len;
        while(c<l->count && l->items[c].spos<off) c++;
        if(c==l->count || l->items[c].spos!=off) return 0;
    }
    return 1;
}

/* Same data, but extents end only where a chunk ends. Returns 0 if a chunk
   itself is stored in two places. */
static int build_aligned_ssif_extents(Extent *exS,size_t exS_count,const Layout *l,ExtArr *out){
    memset(out,0,sizeof(*out));
    for(size_t k=0;k<l->count;k++){
        ExtArr v=slice_extents(exS,exS_count,l->items[k].spos,l->items[k].size);
        ExtArr one; memset(&one,0,sizeof(one));
        for(size_t j=0;j<v.count;j++) ea_append(&one,v.items[j]);
        int ok=one.count==1;
        if(ok) ea_append(out,one.items[0]);
        free(v.items); free(one.items);
        if(!ok){ free(out->items); memset(out,0,sizeof(*out)); return 0; }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Repair planner                                                      */
/* ------------------------------------------------------------------ */

#define FIX_REALIGN 1  /* cut SSIF extents at chunk boundaries */
#define FIX_BASE    2  /* rebuild the base view from the SSIF */
#define FIX_DEP     4  /* rebuild the dependent view from the SSIF */
#define FIX_SSIF    8  /* rebuild the SSIF from the view files */
#define FIX_DECRYPT 16 /* replace encrypted blocks by their decrypted copy */

typedef struct {
    char stem[64],dstem[64];
    int fix;
    Node *B,*D,*S;
    uint64_t *cB,*cD;
    int nB,nD;
    Compare cmp;       /* order and differing chunks */
    PairKind kind;
    size_t pair;       /* index into the report */
} Todo;

static void todo_free(Todo *t){
    node_free(t->B); node_free(t->D); node_free(t->S);
    free(t->cB); free(t->cD); compare_free(&t->cmp);
}

/* Bytes of a file that its descriptors cover. */
static uint64_t readable(const Node *n){
    uint64_t sum=0;
    for(size_t i=0;i<n->ads.count;i++) if(n->ads.items[i].type==0) sum+=n->ads.items[i].len;
    return sum<n->info?sum:n->info;
}

static void add_change(PairStatus *p,const char *fmt,...){
    size_t used=strlen(p->change);
    if(used) used+=(size_t)snprintf(p->change+used,sizeof(p->change)-used,", ");
    if(used>=sizeof(p->change)) return;
    va_list ap; va_start(ap,fmt); vsnprintf(p->change+used,sizeof(p->change)-used,fmt,ap); va_end(ap);
}

static void rewrite(Udf *u,Report *rep,PairStatus *p,const char *part,Node *n,ExtArr *ex,uint64_t length,int alloc,int counts_aed){
    for(size_t i=0;i<rep->fixed.count;i++)
        if(strcasecmp(rep->fixed.items[i],n->name)==0) udf_error("%s is shared by several 3D clips that need different repairs",n->name);
    uint64_t sum=0; for(size_t i=0;i<ex->count;i++) sum+=ex->items[i].len;
    if(sum!=length) udf_error("%s: The rebuilt extents do not add up to the file length",n->name);
    uint64_t had=readable(n);
    udf_rewrite_file(u,n,ex->items,ex->count,length,alloc,counts_aed);
    if(had!=length){
        char was[64],now[64]; fmt_size(had,was,sizeof(was)); fmt_size(length,now,sizeof(now));
        add_change(p,"%s %s -> %s",part,was,now);
    }
    else if(n->ads.count!=ex->count) add_change(p,"%s %zu -> %zu extents",part,n->ads.count,ex->count);
    else add_change(p,"%s %zu extent%s moved",part,ex->count,plural(ex->count));
    names_add(&rep->fixed,n->name);
}

static void plan_pair(Udf *u,Report *rep,Todo *t){
    PairStatus *p=&rep->pairs[t->pair];
    p->change[0]=0;
    Node *S=t->S;
    if(S->alloc!=0 && S->alloc!=1) udf_error("Reference file uses embedded allocation.");
    int counts_aed=S->chain.count>0 && S->lbr==(S->info+BS-1)/BS+S->chain.count;
    uint64_t eB=0,eD=0;
    for(int i=0;i<t->nB;i++) eB+=t->cB[i];
    for(int i=0;i<t->nD;i++) eD+=t->cD[i];

    if(t->fix&FIX_DECRYPT){
        RunList rs,rb,rd;
        if(!runs_of(u,S,&rs)||!runs_of(u,t->B,&rb)||!runs_of(u,t->D,&rd)) udf_error("Stream allocations could not be read.");
        size_t n=0;
        for(size_t i=0;i<t->cmp.count;i++){
            Diff *d=&t->cmp.diffs[i];
            const RunList *v=d->c.key=='B'?&rb:&rd;
            uint64_t s=d->c.spos/BS, at=d->c.vpos/BS, len=sectors(d->c.size);
            if(d->state==CHUNK_SSIF_ENCRYPTED) n+=chunk_decrypt(u->img,&rs,s,v,at,len);
            else if(d->state==CHUNK_VIEW_ENCRYPTED) n+=chunk_decrypt(u->img,v,at,&rs,s,len);
        }
        runs_free(&rs); runs_free(&rb); runs_free(&rd);
        rep->decrypted+=n;
        add_change(p,"%zu sectors decrypted",n);
        if(t->fix==FIX_DECRYPT) return;
    }

    size_t exS_count=0;
    Extent *exS=extents_of(u,S,&exS_count);

    if(t->fix&FIX_SSIF){
        size_t ecB,ecD;
        Extent *exB=extents_of(u,t->B,&ecB), *exD=extents_of(u,t->D,&ecD);
        if(!exB||!exD) udf_error("Valid view-file allocations could not be read.");
        ExtArr newS=build_ssif_from_views(exB,ecB,exD,ecD,t->cB,t->nB,t->cD,t->nD,t->cmp.order);
        rewrite(u,rep,p,"SSIF",S,&newS,eB+eD,S->alloc,counts_aed);
        free(newS.items); free(exB); free(exD); free(exS);
        return;
    }

    if(!exS) udf_error("SSIF allocation is not readable.");
    Layout l=interleave_layout(t->cB,t->nB,t->cD,t->nD,t->cmp.order);
    if(t->fix&FIX_REALIGN){
        ExtArr newS;
        if(build_aligned_ssif_extents(exS,exS_count,&l,&newS)){
            rewrite(u,rep,p,"SSIF",S,&newS,S->info,S->alloc,counts_aed);
            free(exS); exS=newS.items; exS_count=newS.count;
        } else if(t->fix==FIX_REALIGN) udf_error("Cannot build chunk-aligned SSIF extents.");
    }
    if(t->fix&FIX_BASE){
        ExtArr e=build_view_from_ssif(exS,exS_count,&l,'B');
        rewrite(u,rep,p,"Base",t->B,&e,eB,S->alloc,counts_aed); free(e.items);
    }
    if(t->fix&FIX_DEP){
        ExtArr e=build_view_from_ssif(exS,exS_count,&l,'D');
        rewrite(u,rep,p,"Dependent",t->D,&e,eD,S->alloc,counts_aed); free(e.items);
    }
    free(l.items); free(exS);
}

/* ------------------------------------------------------------------ */
/* Diagnosis                                                           */
/* ------------------------------------------------------------------ */

/* Decides what is wrong with a pair. Sets t->fix, its kind and the severity, or
   returns why it cannot be repaired. t->fix is 0 for a pair without problems. */
static const char *diagnose(Udf *u,Options *opt,Todo *t,int okB,int okD,int okS,int *severity){
    Image *img=u->img;
    int known=layout_known(t->nB,t->nD);
    RunList rs,rb,rd; memset(&rs,0,sizeof(rs)); memset(&rb,0,sizeof(rb)); memset(&rd,0,sizeof(rd));
    const char *orders[2]={"DB","BD"};
    const char *status=NULL;
    /* Before a copy is given up for another, compare all of it. */
    int full=opt->apply||opt->full_check;
    *severity=SEV_BROKEN;
    if(!t->B||!t->D) return "A stream file is missing";
    if(okB) runs_of(u,t->B,&rb);
    if(okD) runs_of(u,t->D,&rd);
    if(okS) runs_of(u,t->S,&rs);

    if(!okS){
        if(!okB||!okD) status="No complete data source";
        else if(!known) status="Unsupported asymmetric clip tables";
        else if(t->S->info>t->B->info+t->D->info) status="The SSIF is larger than its clips";
        else if(!opt->no_data_check && (stream_view_at(img,&rb,0,runs_total(&rb))!='B' || stream_view_at(img,&rd,0,runs_total(&rd))!='D'))
            status="The stream files do not hold the expected 3D views";
        else {
            /* The chunk stored first on the disc comes first in the SSIF. */
            strcpy(t->cmp.order,opt->order[0]?opt->order:rd.items[0].sec<rb.items[0].sec?"DB":"BD");
            t->fix=FIX_SSIF;
            t->kind=PK_SSIF_CUT;
        }
        goto done;
    }

    if(okB&&okD){
        for(int o=0;o<2;o++){
            Compare c=compare_sectors(&rs,&rb,&rd,t->cB,t->nB,t->cD,t->nD,orders[o]);
            if(!t->cmp.order[0] || c.count<t->cmp.count){ compare_free(&t->cmp); t->cmp=c; }
            else compare_free(&c);
        }
    }
    int shared=okB&&okD&&(t->cmp.shared_b||t->cmp.shared_d);
    if(!shared){
        /* No common sectors to go by, so look at the data. */
        const char *found=NULL;
        if(!known){ status="Unsupported asymmetric clip tables"; goto done; }
        for(int o=0;o<2 && !found;o++){
            if(opt->order[0] && strcmp(opt->order,orders[o])) continue;
            if(opt->no_data_check || check_order(img,&rs,t->cB,t->nB,t->cD,t->nD,orders[o])==1) found=orders[o];
        }
        if(!found){ status="The SSIF does not hold both 3D views in a known order"; goto done; }
        compare_free(&t->cmp);
        if(okB&&okD) t->cmp=compare_sectors(&rs,&rb,&rd,t->cB,t->nB,t->cD,t->nD,found);
        strcpy(t->cmp.order,found);
    }

    size_t ec; Extent *exS=extents_of(u,t->S,&ec);
    Layout l=interleave_layout(t->cB,t->nB,t->cD,t->nD,t->cmp.order);
    int aligned=exS && ssif_alignment_ok(exS,ec,&l);
    if(!aligned){
        ExtArr e;
        if(build_aligned_ssif_extents(exS,ec,&l,&e)) free(e.items);
        else aligned=1; /* a chunk is stored in two places; leave it */
    }
    free(l.items); free(exS);
    int realign=aligned?0:FIX_REALIGN;

    if(!okB||!okD){
        t->fix=realign|(okB?0:FIX_BASE)|(okD?0:FIX_DEP);
        /* The other view may be a separate copy; bring both back in line. */
        if(okB||okD){
            Compare c=compare_sectors(&rs,&rb,&rd,t->cB,t->nB,t->cD,t->nD,t->cmp.order);
            ChunkState worst=CHUNK_SAME;
            for(size_t i=0;i<c.count;i++){
                Chunk *k=&c.diffs[i].c;
                if(!(k->key=='B'?okB:okD)) continue;
                if(k->key=='D' || !c.shared_b) t->fix|=k->key=='B'?FIX_BASE:FIX_DEP;
                if(opt->no_data_check) continue;
                ChunkState st=chunk_compare(img,&rs,k->spos/BS,k->key=='B'?&rb:&rd,k->vpos/BS,sectors(k->size),full);
                if(st!=CHUNK_SAME && st!=CHUNK_VIEW_BAD) worst=st;
                else if(st==CHUNK_VIEW_BAD) t->fix|=k->key=='B'?FIX_BASE:FIX_DEP;
            }
            compare_free(&c);
            if(worst!=CHUNK_SAME){ t->fix=0; status="One stream file is incomplete and the SSIF does not match the other"; goto done; }
        }
        t->kind=PK_CUT;
        goto done;
    }

    int count[CHUNK_CONFLICT+1]={0};
    int badviews=0,copies=0;
    for(size_t i=0;i<t->cmp.count;i++){
        Diff *d=&t->cmp.diffs[i];
        const RunList *v=d->c.key=='B'?&rb:&rd;
        int side=d->c.key=='B'?FIX_BASE:FIX_DEP;
        if(!opt->no_data_check) d->state=chunk_compare(img,&rs,d->c.spos/BS,v,d->c.vpos/BS,sectors(d->c.size),full);
        count[d->state]++;
        if(d->state==CHUNK_VIEW_BAD) badviews|=side;
        copies|=side;
    }
    /* Discs may store the last base chunks twice, once for 2D and once for
       3D playback, to shorten a jump. That is by design. */
    int authored=t->cmp.count==0 || (t->cmp.shared_b && !(copies&FIX_DEP));
    int layout=realign|(authored?0:copies); /* optional, but part of any other repair */
    if(count[CHUNK_CONFLICT]) status="SSIF and stream files hold different data";
    else if(count[CHUNK_BOTH_BAD]){ status="Stream data is damaged in both copies"; *severity=SEV_LOST; }
    else if(count[CHUNK_SSIF_BAD]&&count[CHUNK_VIEW_BAD]) status="SSIF and stream files are both damaged";
    else if(count[CHUNK_SSIF_BAD]+count[CHUNK_VIEW_BAD] && count[CHUNK_SSIF_ENCRYPTED]+count[CHUNK_VIEW_ENCRYPTED])
        status="Stream data is both damaged and encrypted";
    else if(count[CHUNK_SSIF_ENCRYPTED]+count[CHUNK_VIEW_ENCRYPTED]) { t->fix=FIX_DECRYPT|layout; t->kind=PK_ENCRYPTED; }
    else if(count[CHUNK_SSIF_BAD]) { t->fix=FIX_SSIF; t->kind=PK_DAMAGED; }
    else if(count[CHUNK_VIEW_BAD]){ t->fix=badviews|layout; t->kind=PK_DAMAGED; }
    else {
        *severity=SEV_COMPAT;
        t->fix=layout;
        t->kind=layout&(FIX_BASE|FIX_DEP)?PK_COPY:PK_LAYOUT;
    }
done:
    runs_free(&rs); runs_free(&rb); runs_free(&rd);
    return status;
}

/* The one dependent clip that belongs to an SSIF. Playlists can name several. */
static Clpi *choose_dependent(PairArr *pairs,ClpiArr *clpi,const char *stem,Clpi *base,Node *S,char *out,size_t outsize,PairState *state,const char **why){
    const char *fit=NULL,*only=NULL; int usable=0,named=0;
    for(size_t i=0;i<pairs->count;i++){
        if(strcasecmp(pairs->items[i].base,stem)) continue;
        named++;
        Clpi *c=clpi_find(clpi,pairs->items[i].dep);
        if(!c||!c->sp_count) continue;
        usable++; only=pairs->items[i].dep;
        if(!fit && ((uint64_t)base->pkts+c->pkts)*PKT==S->info) fit=only;
    }
    if(!fit && usable==1) fit=only;
    if(!fit && usable>1){ *state=PS_FAILED; *why="None of its dependent clips fits the SSIF"; return NULL; }
    if(!fit && !named){
        int n=0;
        for(size_t i=0;i<clpi->count;i++){
            Clpi *c=&clpi->items[i].c;
            if(strcasecmp(clpi->items[i].stem,stem)==0 || !c->sp || c->sp_count!=base->sp_count) continue;
            if(((uint64_t)base->pkts+c->pkts)*PKT==S->info){ fit=clpi->items[i].stem; n++; }
        }
        if(n!=1) fit=NULL;
    }
    if(!fit){ *state=PS_SKIPPED; *why="No dependent clip found"; return NULL; }
    snprintf(out,outsize,"%s",fit);
    return clpi_find(clpi,fit);
}

/* ------------------------------------------------------------------ */
/* Analysis                                                            */
/* ------------------------------------------------------------------ */

static int cmp_strp(const void *a,const void *b){ return strcmp(*(const char**)a,*(const char**)b); }

/* Defects outside the SSIF pairs. They have no second copy to repair from. */
static void check_clips(Udf *udf,DirList *streams,ClpiArr *clpi,PairArr *pairs,StrArr *ssif,Report *rep){
    for(size_t i=0;i<clpi->count;i++){
        const char *stem=clpi->items[i].stem;
        int in3d=0;
        for(size_t k=0;k<rep->pairs_count && !in3d;k++) in3d=!strcasecmp(rep->pairs[k].stem,stem)||!strcasecmp(rep->pairs[k].dstem,stem);
        if(in3d) continue;
        Node *n=load_m2ts(udf,streams,stem);
        if(!n) continue; /* discs do carry clip info without a stream */
        if(!node_ok(udf,n,(uint64_t)clpi->items[i].c.pkts*PKT))names_add(&rep->bad_2d,stem);
        node_free(n);
    }
    for(size_t i=0;i<pairs->count;i++){
        int found=0;
        for(size_t k=0;k<ssif->count && !found;k++) found=!strcasecmp(ssif->items[k],pairs->items[i].base);
        for(size_t k=0;k<i && !found;k++) found=!strcasecmp(pairs->items[k].base,pairs->items[i].base);
        if(!found)names_add(&rep->no_ssif,pairs->items[i].base);
    }
    size_t n;
    if((n=rep->bad_2d.count)) report_finding(rep,SEV_LOST,"%zu incomplete 2D clip%s",n,plural(n));
    if((n=rep->no_ssif.count)) report_finding(rep,SEV_LOST,"%zu SSIF file%s missing",n,plural(n));
}

/* The clip that makes up more than half of all 3D video, if there is one. */
static void find_main_movie(Report *rep){
    uint64_t total=0; PairStatus *big=NULL;
    for(size_t i=0;i<rep->pairs_count;i++){
        PairStatus *p=&rep->pairs[i];
        total+=p->bytes;
        if(!big || p->bytes>big->bytes) big=p;
    }
    if(big && big->bytes>total/2) big->main_movie=1;
}

/* Stages the change for one pair, or leaves everything as it was. */
static void try_plan(Udf *udf,Report *rep,Todo *t){
    ImageSnap snap; image_snapshot(udf->img,&snap);
    size_t fixed=rep->fixed.count, decrypted=rep->decrypted;
    ErrCtx *saved=g_err, local;
    volatile int ok=0;
    g_err=&local;
    if(!setjmp(local.jb)){ plan_pair(udf,rep,t); ok=1; }
    g_err=saved;
    if(ok){ free(snap.pending); return; }
    PairStatus *p=&rep->pairs[t->pair];
    p->state=PS_FAILED;
    snprintf(p->reason,sizeof(p->reason),"%.250s",local.msg);
    size_t n=strlen(p->reason);
    if(n && p->reason[n-1]=='.') p->reason[n-1]=0;
    if(p->severity!=SEV_COMPAT) rep->problems++;
    names_cut(&rep->fixed,fixed);
    rep->decrypted=decrypted;
    image_restore(udf->img,&snap);
    udf_refresh(udf);
}

#define NOT_3D "Not a 3D Blu-ray"

static Report *analyse_iso(Udf *udf, Options *opt) {
    Report *rep = report_create();
    rep->metadata_repaired = udf_repair_overlapping_metadata(udf);
    if (udf->maps_count > 1 && udf->maps[1].kind == 1 && udf->maps[1].ext.count > 1)
        report_finding(rep, SEV_COMPAT, "File system metadata is split up; some players cannot read it");

    Node *streams = udf_lookup_path(udf, "BDMV/STREAM");
    Node *ssifd = udf_lookup_path(udf, "BDMV/STREAM/SSIF");
    Node *clipd = udf_lookup_path(udf, "BDMV/CLIPINF");
    Node *pld = udf_lookup_path(udf, "BDMV/PLAYLIST");
    if(!streams || !clipd) udf_error(NOT_3D ": There is no BDMV/STREAM or BDMV/CLIPINF folder");
    if(!ssifd) udf_error(NOT_3D ": There is no BDMV/STREAM/SSIF folder");

    DirList streams_dir = udf_listdir(udf, streams);
    DirList ssif_dir = udf_listdir(udf, ssifd);
    DirList clip_dir = udf_listdir(udf, clipd);

    ClpiArr clpi; memset(&clpi,0,sizeof(clpi));
    for(size_t i=0;i<clip_dir.count;i++){
        if(!ends_with_ci(clip_dir.items[i].name,".CLPI")) continue;
        Node *volatile cn=NULL;
        unsigned char *volatile data=NULL; size_t len=0;
        ErrCtx *saved=g_err; ErrCtx local; int volatile ok=1;
        if(saved){
            g_err=&local;
            if(setjmp(local.jb)) ok=0;
            else { cn=udf_load(udf,clip_dir.items[i].ref,clip_dir.items[i].lbn,clip_dir.items[i].name); data=udf_read_file(udf,cn,&len); }
            g_err=saved;
        } else { cn=udf_load(udf,clip_dir.items[i].ref,clip_dir.items[i].lbn,clip_dir.items[i].name); data=udf_read_file(udf,cn,&len); }
        if(!ok){ if(data) free(data); if(cn) node_free(cn); continue; }
        Clpi c=parse_clpi(data,len);
        free(data); node_free(cn);
        if(!c.valid) continue;
        char stem[64]; stem_of_name(clip_dir.items[i].name,stem,sizeof(stem));
        for(char *p=stem;*p;p++) *p=(char)toupper((unsigned char)*p);
        if(clpi.count==clpi.cap){ clpi.cap=clpi.cap?clpi.cap*2:64; clpi.items=realloc(clpi.items,clpi.cap*sizeof(ClpiEntry)); if(!clpi.items)udf_error("Out of memory."); }
        memset(&clpi.items[clpi.count],0,sizeof(ClpiEntry));
        strcpy(clpi.items[clpi.count].stem,stem);
        clpi.items[clpi.count].c=c;
        clpi.count++;
    }

    PairArr pairs; memset(&pairs,0,sizeof(pairs));
    if(pld){
        DirList pl_dir=udf_listdir(udf,pld);
        for(size_t volatile i=0;i<pl_dir.count;i++){
            if(!ends_with_ci(pl_dir.items[i].name,".MPLS")) continue;
            Node *volatile pn=NULL; unsigned char *volatile data=NULL; size_t len=0;
            ErrCtx *saved=g_err; ErrCtx local; int volatile ok=1;
            if(saved){
                g_err=&local;
                if(setjmp(local.jb)) ok=0;
                else { pn=udf_load(udf,pl_dir.items[i].ref,pl_dir.items[i].lbn,pl_dir.items[i].name); data=udf_read_file(udf,pn,&len); }
                g_err=saved;
            } else { pn=udf_load(udf,pl_dir.items[i].ref,pl_dir.items[i].lbn,pl_dir.items[i].name); data=udf_read_file(udf,pn,&len); }
            if(!ok){ if(data) free(data); if(pn) node_free(pn); continue; }
            MplsPairs mp=parse_mpls_pairs(data,len);
            free(data); node_free(pn);
            for(size_t j=0;j<mp.count;j++) pair_add(&pairs,mp.bases[j],mp.deps[j]);
            mpls_pairs_free(&mp);
        }
        free(pl_dir.items);
    }

    StrArr ssif_stems; memset(&ssif_stems,0,sizeof(ssif_stems));
    for(size_t i=0;i<ssif_dir.count;i++){
        if(ends_with_ci(ssif_dir.items[i].name,".SSIF")){
            char stem[64]; stem_of_name(ssif_dir.items[i].name,stem,sizeof(stem));
            for(char *p=stem;*p;p++) *p=(char)toupper((unsigned char)*p);
            sa_push(&ssif_stems,stem);
        }
    }
    qsort(ssif_stems.items,ssif_stems.count,sizeof(char*),cmp_strp);

    Todo *todos=NULL; size_t todo_count=0,todo_cap=0;

    for(size_t si=0;si<ssif_stems.count;si++){
        const char *stem=ssif_stems.items[si];
        Clpi *basec=clpi_find(&clpi,stem);
        if(!basec || basec->sp_count==0){
            report_pair(rep,stem,NULL,PS_SKIPPED,SEV_COMPAT,"No interleaving table");
            continue;
        }
        char ssifname[256]; snprintf(ssifname,sizeof(ssifname),"%s.SSIF",stem);
        DirEntry *sse=find_entry(&ssif_dir,ssifname);
        if(!sse) continue;
        Node *S=udf_load(udf,sse->ref,sse->lbn,sse->name);

        char dbuf[64]; dbuf[0]=0;
        const char *why=NULL;
        PairState why_state=PS_SKIPPED;
        Clpi *depc=choose_dependent(&pairs,&clpi,stem,basec,S,dbuf,sizeof(dbuf),&why_state,&why);
        if(!depc){
            report_pair(rep,stem,NULL,why_state,SEV_BROKEN,why);
            node_free(S);
            continue;
        }

        size_t nB=0,nD=0;
        uint64_t *cB=chunk_sizes(basec,&nB);
        uint64_t *cD=chunk_sizes(depc,&nD);

        int invalid=0;
        /* 192-byte packets fill sectors only in groups of 32, one aligned unit. */
        for(size_t i=0;i<nB;i++) if(cB[i]%UNIT_BYTES) invalid=1;
        for(size_t i=0;i<nD;i++) if(cD[i]%UNIT_BYTES) invalid=1;
        for(size_t i=1;i<basec->sp_count;i++) if(basec->sp[i-1]>=basec->sp[i]) invalid=1;
        for(size_t i=1;i<depc->sp_count;i++) if(depc->sp[i-1]>=depc->sp[i]) invalid=1;
        if(basec->sp[basec->sp_count-1]>=basec->pkts || depc->sp[depc->sp_count-1]>=depc->pkts) invalid=1;
        if(basec->sp[0]!=0) invalid=1;
        if(depc->sp[0]!=0) invalid=1;
        if(invalid){
            report_pair(rep,stem,dbuf,PS_FAILED,SEV_BROKEN,"Invalid extent tables");
            free(cB); free(cD); node_free(S);
            continue;
        }

        uint64_t eB=(uint64_t)basec->pkts*PKT;
        uint64_t eD=(uint64_t)depc->pkts*PKT;
        uint64_t eS=eB+eD;

        Node *B=load_m2ts(udf,&streams_dir,stem);
        Node *D=load_m2ts(udf,&streams_dir,dbuf);

        int okB=node_ok(udf,B,eB);
        int okD=node_ok(udf,D,eD);
        int okS=node_ok(udf,S,eS);

        Todo t; memset(&t,0,sizeof(t));
        snprintf(t.stem,sizeof(t.stem),"%s",stem); snprintf(t.dstem,sizeof(t.dstem),"%s",dbuf);
        t.B=B; t.D=D; t.S=S; t.cB=cB; t.cD=cD; t.nB=(int)nB; t.nD=(int)nD;
        int severity=SEV_BROKEN;
        const char *reason=diagnose(udf,opt,&t,okB,okD,okS,&severity);
        PairStatus *ps=report_pair(rep,stem,dbuf,reason?PS_FAILED:t.fix?PS_FIXABLE:PS_OK,severity,reason);
        ps->bytes=eS; ps->kind=t.kind;
        if(t.fix && t.kind==PK_CUT){ ps->have=readable(okB?D:B); ps->want=okB?eD:eB; }
        if(t.fix && t.kind==PK_SSIF_CUT){ ps->have=readable(S); ps->want=eS; }
        t.pair=rep->pairs_count-1;
        if(!t.fix){ todo_free(&t); continue; }
        if(todo_count==todo_cap){ todo_cap=todo_cap?todo_cap*2:16; todos=realloc(todos,todo_cap*sizeof(Todo)); if(!todos)udf_error("Out of memory."); }
        todos[todo_count++]=t;
    }

    find_main_movie(rep);

    /* Repairs first, so that optional changes cannot get in their way. */
    for(size_t i=0;i<todo_count;i++)
        if(rep->pairs[todos[i].pair].severity!=SEV_COMPAT) try_plan(udf,rep,&todos[i]);

    /* Optional changes are planned even if they are not wanted, to know what
       they would do, and then dropped. */
    ImageSnap snap; image_snapshot(udf->img,&snap);
    size_t fixed=rep->fixed.count, before=udf->img->pending_count;
    for(size_t i=0;i<todo_count;i++)
        if(rep->pairs[todos[i].pair].severity==SEV_COMPAT) try_plan(udf,rep,&todos[i]);
    /* Growing the metadata moves the end of the image, so this comes last. */
    rep->anchors_missing=udf_repair_end_anchors(udf);
    if(!opt->optional && udf->img->pending_count!=before){
        image_restore(udf->img,&snap);
        udf_refresh(udf);
        names_cut(&rep->fixed,fixed);
    } else free(snap.pending);
    for(size_t i=0;i<todo_count;i++) todo_free(&todos[i]);
    free(todos);

    /* After planning, so that damage a repair takes care of does not count. */
    check_image(udf,&streams_dir,opt->no_data_check?READ_NONE:opt->full_check?READ_ALL:READ_SAMPLES,rep);
    check_clips(udf,&streams_dir,&clpi,&pairs,&ssif_stems,rep);

    for(size_t i=0;i<ssif_stems.count;i++) free(ssif_stems.items[i]);
    free(ssif_stems.items);
    for(size_t i=0;i<clpi.count;i++) free(clpi.items[i].c.sp);
    free(clpi.items);
    for(size_t i=0;i<pairs.count;i++){ (void)i; }
    free(pairs.items);
    free(streams_dir.items); free(ssif_dir.items); free(clip_dir.items);
    if(streams) node_free(streams);
    if(ssifd) node_free(ssifd);
    if(clipd) node_free(clipd);
    if(pld) node_free(pld);
    return rep;
}

/* ------------------------------------------------------------------ */
/* Human-readable output                                               */
/* ------------------------------------------------------------------ */

static const char *base_name(const char *path){
    const char *b=path;
    for(const char *p=path;*p;p++) if(*p=='/'||*p=='\\') b=p+1;
    return b;
}

/* One row in folder mode: the worst problem, and how many others there are. */
static Label print_row(const char *name,int width,const Items *l,int unchanged){
    ui_clear();
    Label label=l->count?l->items[0].label:L_OK;
    ui_label(label);
    if(!l->count){ printf("%s\n",name); return label; }
    ui_name(name,width);
    printf("  %s",l->items[0].text);
    int more=0,optional=0;
    if(label==L_REPAIR||label==L_OPTIONAL||label==L_FIXED) for(size_t i=1;i<l->count;i++){
        const Item *it=&l->items[i];
        if(it->label==L_NOTE) continue;
        if(it->is_optional && !l->items[0].is_optional) optional+=it->count; else more+=it->count;
    }
    if(more && optional) printf(" (+%d more, +%d optional)",more,optional);
    else if(more||optional) printf(" (+%d %s)",more+optional,more?"more":"optional");
    printf("%s\n",unchanged?", not changed":"");
    return label;
}

static void print_header(const char *path,Image *img,Report *rep,int healthy){
    char sz[64]; fmt_size(img->orig_size,sz,sizeof(sz));
    ui_clear();
    if(healthy) ui_label(L_OK);
    printf("%s   %s, %zu 3D clip%s\n%s",base_name(path),sz,rep->pairs_count,plural(rep->pairs_count),healthy?"":"\n");
}

static size_t set_realtime_stream_types(Udf *u, size_t *file_count, int patch) {
    Node *streams = udf_lookup_path(u, "BDMV/STREAM");
    Node *ssif = udf_lookup_path(u, "BDMV/STREAM/SSIF");
    if (!streams || !ssif)
        udf_error("BDMV/STREAM or BDMV/STREAM/SSIF not found.");

    size_t mismatches = 0;
    Node *dirs[] = {streams, ssif};
    const char *suffixes[] = {".M2TS", ".SSIF"};
    for (size_t d = 0; d < 2; d++) {
        DirList entries = udf_listdir(u, dirs[d]);
        for (size_t i = 0; i < entries.count; i++) {
            if (!ends_with_ci(entries.items[i].name, suffixes[d])) continue;
            Node *n = udf_load(u, entries.items[i].ref, entries.items[i].lbn, entries.items[i].name);
            (*file_count)++;
            if (n->ftype != UDF_FT_REALTIME) {
                mismatches++;
                if (patch) udf_set_file_type(u, n, UDF_FT_REALTIME);
            }
            node_free(n);
        }
        free(entries.items);
        node_free(dirs[d]);
    }
    return mismatches;
}

/* Checks the staged repair against the image on disk before anything is
   written. Returns the expected file map, or NULL with the reason in msg. */
static FileMap *verify_staged(const char *path,Udf *udf,Options *opt,Report *rep,char *msg,size_t msgsize){
    ErrCtx *saved=g_err, local;
    FileMap *volatile map=NULL;
    volatile int ok=0;
    g_err=&local;
    if(!setjmp(local.jb)){ map=filemap_create(udf); check_staged(path,udf,map,opt->apply||opt->full_check,rep); ok=1; }
    g_err=saved;
    if(ok) return map;
    snprintf(msg,msgsize,"%s",local.msg);
    filemap_free(map);
    return NULL;
}

/* Writes the staged sectors and checks the result from a fresh read. */
static int write_and_verify(const char *path,Options *opt,Image *img,FileMap *expected,char *msg,size_t msgsize){
    image_apply(img);
    Image *img2=image_open(path);
    Udf *udf2=udf_create(img2);
    FileMap *found=filemap_create(udf2);
    int ok=filemap_equal(expected,found,msg,msgsize);
    filemap_free(found);
    if(ok){
        Options dry=*opt; dry.apply=0;
        Report *rep=analyse_iso(udf2,&dry);
        size_t files=0;
        if(rep->problems || img2->pending_count || (opt->realtime_streams && set_realtime_stream_types(udf2,&files,0))){
            snprintf(msg,msgsize,"the analysis still reports issues"); ok=0;
        }
        report_free(rep);
    }
    udf_destroy(udf2); image_close(img2);
    return ok;
}

int run_single(const char *path, Options *opt) {
    ui_live("Checking %s…",base_name(path));
    Image *img=image_open(path);
    Udf *udf=udf_create(img);
    Report *rep=analyse_iso(udf,opt);
    size_t files=0, types=set_realtime_stream_types(udf,&files,opt->realtime_streams);
    size_t plain=opt->realtime_streams?0:types;
    if(plain) types=0;
    FileMap *map=NULL;
    char msg[1024]="";
    int refused=0, failed=0, done=0;
    if(img->pending_count && !rep->problems){
        map=verify_staged(path,udf,opt,rep,msg,sizeof(msg));
        refused=!map;
    }
    int blocked=refused||rep->problems;
    if(opt->apply && map){
        ui_live("Repairing %s…",base_name(path));
        done=write_and_verify(path,opt,img,map,msg,sizeof(msg));
        failed=!done;
    }

    Items l=items_build(rep,opt,done);
    int repair=0, optional=0, problems=0;
    for(size_t i=0;i<l.count;i++){
        if(l.items[i].label==L_REPAIR) repair=1;
        if(l.items[i].label==L_OPTIONAL) optional=1;
        if(l.items[i].label!=L_NOTE) problems=1;
    }
    if(refused) items_add(&l,L_ERROR,1,"The planned changes failed the safety check: %s",msg);
    if(failed) items_add(&l,L_FAILED,1,"Verification after writing failed: %s",msg);
    if(types) items_add(&l,done?L_FIXED:L_OPTIONAL,1,done?"%zu stream file%s set to the RealtimeFile type":"%zu stream file%s without the RealtimeFile type",types,plural(types));
    else if(opt->realtime_streams) items_add(&l,L_NOTE,1,"All stream files already have the RealtimeFile type");
    else if(plain) items_add(&l,L_NOTE,1,"%zu stream file%s without the RealtimeFile type (-realtime-streams sets it)",plain,plural(plain));

    print_header(path,img,rep,!problems && !refused && !failed && !types);
    print_items(&l);
    if(opt->chatty) print_clip_table(rep,done,opt->optional);

    if(failed) printf("\nUse -undo to restore the image.\n");
    else if(done) printf("\nRepairs written and verified. Undo file: %s.udffix-undo\n",base_name(path));
    else if(blocked) printf("\nThis ISO cannot be repaired.%s\n",opt->apply?" No changes were made.":"");
    else if(opt->apply && optional) printf("\nNo changes were made. Add -optional to include optional changes.\n");
    else if(opt->apply && problems) printf("\nNo changes were made.\n");
    else if(img->pending_count && opt->optional) printf("\nAdd -apply to write the changes.\n");
    else if(img->pending_count) printf("\nAdd -apply to %s%s.\n",repair?"repair":"write the changes",optional?", or -apply -optional to include optional changes":"");
    else if(optional) printf("\nAdd -apply -optional to make the optional changes.\n");

    items_free(&l);
    filemap_free(map);
    report_free(rep); udf_destroy(udf); image_close(img);
    return blocked||failed?1:0;
}

/* ------------------------------------------------------------------ */
/* Folder / batch mode                                                 */
/* ------------------------------------------------------------------ */

/* Scans one image and, if asked to and possible, repairs it. */
static void process_image(const char *path,Options *opt,Items *l){
    Image *img=image_open(path);
    Udf *udf=udf_create(img);
    Report *rep=analyse_iso(udf,opt);
    char msg[1024]="";
    FileMap *map=NULL;
    if(img->pending_count && !rep->problems){
        map=verify_staged(path,udf,opt,rep,msg,sizeof(msg));
        if(!map) items_add(l,L_ERROR,1,"The planned changes failed the safety check: %s",msg);
        else if(opt->apply && !write_and_verify(path,opt,img,map,msg,sizeof(msg)))
            items_add(l,L_FAILED,1,"Verification after writing failed; use -undo: %s",msg);
    }
    if(!l->count) *l=items_build(rep,opt,opt->apply && map);
    filemap_free(map);
    report_free(rep); udf_destroy(udf); image_close(img);
}

static void try_process_image(const char *path,Options *opt,Items *l){
    ErrCtx *saved=g_err, local;
    volatile int ok=0;
    g_err=&local;
    if(!setjmp(local.jb)){ process_image(path,opt,l); ok=1; }
    g_err=saved;
    if(!ok){
        items_free(l);
        size_t n=strlen(local.msg);
        if(n && local.msg[n-1]=='.') local.msg[n-1]=0;
        items_add(l,strncmp(local.msg,NOT_3D,strlen(NOT_3D))?L_ERROR:L_SKIPPED,1,"%s",local.msg);
    }
    image_close_all(); /* an error leaves images open */
}

static int iso_name_cmp(const void *a,const void *b){ return strcasecmp(*(const char**)a,*(const char**)b); }

static void print_total(int *first,int n,const char *fmt,const char *many){
    if(!n) return;
    printf("%s%d ",*first?"":", ",n);
    printf(fmt,n==1?"":many);
    *first=0;
}

int run_folder(const char *folder, Options *opt) {
    DIR *d=opendir(folder);
    if(!d) udf_error("Cannot open folder (%s).",folder);
    StrArr names; memset(&names,0,sizeof(names));
    struct dirent *ent;
    while((ent=readdir(d))!=NULL){
        if(!ends_with_ci(ent->d_name,".iso")) continue;
        char full[4096]; snprintf(full,sizeof(full),"%s/%s",folder,ent->d_name);
        struct _stat64 st;
        if(_stat64(full,&st)!=0 || (st.st_mode & _S_IFMT)!=_S_IFREG) continue;
        sa_push(&names,ent->d_name);
    }
    closedir(d);
    if(names.count==0){
        printf("No ISO files found in %s\n",folder);
        free(names.items);
        return 1;
    }
    qsort(names.items,names.count,sizeof(char*),iso_name_cmp);

    printf("3D Blu-ray ISO Repair v%s: %s %zu ISO%s in %s\n\n",BR3D_VERSION,opt->apply?"Repairing":"Scanning",names.count,plural(names.count),folder);
    fflush(stdout);

    char **titles=xm(names.count*sizeof(char*));
    for(size_t i=0;i<names.count;i++){
        titles[i]=xm(strlen(names.items[i])+1);
        strcpy(titles[i],names.items[i]);
        titles[i][strlen(titles[i])-4]=0; /* without .iso */
    }
    int width=ui_name_width(titles,names.count);

    int n[L_COUNT]={0}, rows=0;
    for(size_t i=0;i<names.count;i++){
        char path[4096]; snprintf(path,sizeof(path),"%s/%s",folder,names.items[i]);
        int bad=(int)i-n[L_OK]-n[L_SKIPPED]-n[L_FIXED];
        if(bad) ui_live("[%zu/%zu, %d found] %s",i+1,names.count,bad,titles[i]);
        else ui_live("[%zu/%zu] %s",i+1,names.count,titles[i]);
        Items l; memset(&l,0,sizeof(l));
        try_process_image(path,opt,&l);
        Label label=l.count?l.items[0].label:L_OK;
        if(label!=L_OK || opt->show_all){
            print_row(titles[i],width,&l,opt->apply && (label==L_RERIP||label==L_OPTIONAL));
            rows++;
        }
        n[label]++;
        items_free(&l);
        free(titles[i]);
        fflush(stdout);
    }
    free(titles);
    ui_clear();

    int first=1;
    printf("%s%zu ISO%s scanned: ",rows?"\n":"",names.count,plural(names.count));
    print_total(&first,n[L_OK],"OK%s","");
    print_total(&first,n[L_FIXED],"fixed%s","");
    print_total(&first,n[L_REPAIR],"to repair%s","");
    print_total(&first,n[L_OPTIONAL],"optional%s","");
    print_total(&first,n[L_NOTE],"with notes%s","");
    print_total(&first,n[L_RERIP],"to re-rip%s","");
    print_total(&first,n[L_FAILED],"failed%s","");
    print_total(&first,n[L_ERROR],"error%s","s");
    print_total(&first,n[L_SKIPPED],"not 3D Blu-ray%s","");
    printf("\n");
    if(opt->apply){
        if(n[L_FIXED]) printf("Undo files are next to the ISOs.\n");
        if(n[L_OPTIONAL]) printf("Add -optional to include optional changes.\n");
    }
    else if(opt->optional && (n[L_REPAIR]||n[L_OPTIONAL])) printf("Add -apply to write the changes.\n");
    else if(n[L_REPAIR]) printf("Add -apply to repair%s.\n",n[L_OPTIONAL]?", or -apply -optional to include optional changes":"");
    else if(n[L_OPTIONAL]) printf("Add -apply -optional to make the optional changes.\n");
    int failed=n[L_ERROR]+n[L_FAILED]+(opt->apply?n[L_RERIP]:0);

    for(size_t i=0;i<names.count;i++) free(names.items[i]);
    free(names.items);
    return failed?1:0;
}
