#include "repair.h"
#include "report.h"
#include "stream.h"
#include "check.h"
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

static void fmt_size(uint64_t n, char *buf, size_t bufsize) {
    if (n >= (1ULL<<30)) snprintf(buf,bufsize,"%.2f GiB",(double)n/(1024.0*1024*1024));
    else if (n >= (1ULL<<20)) snprintf(buf,bufsize,"%.2f MiB",(double)n/(1024.0*1024));
    else if (n >= 1024) snprintf(buf,bufsize,"%.2f KiB",(double)n/1024.0);
    else snprintf(buf,bufsize,"%llu bytes",(unsigned long long)n);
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
} Todo;

static void todo_free(Todo *t){
    node_free(t->B); node_free(t->D); node_free(t->S);
    free(t->cB); free(t->cD); compare_free(&t->cmp);
}

static void rewrite(Udf *u,Report *rep,Node *n,ExtArr *ex,uint64_t length,int alloc,int counts_aed){
    for(size_t i=0;i<rep->fixed_count;i++)
        if(strcasecmp(rep->fixed[i],n->name)==0) udf_error("%s is shared by several 3D clips that need different repairs.",n->name);
    uint64_t sum=0; for(size_t i=0;i<ex->count;i++) sum+=ex->items[i].len;
    if(sum!=length) udf_error("%s: Rebuilt extents do not sum to the file length.",n->name);
    int n_aed=udf_rewrite_file(u,n,ex->items,ex->count,length,alloc,counts_aed,rep);
    char oldsz[64],newsz[64]; fmt_size(n->info,oldsz,sizeof(oldsz)); fmt_size(length,newsz,sizeof(newsz));
    report_say(rep,"  * %s: %s -> %s (%zu -> %zu extents, %d descriptor block(s))",n->name,oldsz,newsz,n->ads.count,ex->count,n_aed);
    report_change(rep,n->name,n->info,length,ex->count,(size_t)n_aed);
    report_mark_fixed(rep,n->name);
}

static void plan_pair(Udf *u,Report *rep,Todo *t){
    Node *S=t->S;
    if(S->alloc!=0 && S->alloc!=1) udf_error("Reference file uses embedded allocation.");
    int counts_aed=S->chain.count>0 && S->lbr==(S->info+BS-1)/BS+S->chain.count;
    uint64_t eB=0,eD=0;
    for(int i=0;i<t->nB;i++) eB+=t->cB[i];
    for(int i=0;i<t->nD;i++) eD+=t->cD[i];
    report_say(rep,"   Interleaving chunk order: %c,%c",t->cmp.order[0],t->cmp.order[1]);

    if(t->fix&FIX_DECRYPT){
        RunList rs,rb,rd;
        if(!runs_of(u,S,&rs)||!runs_of(u,t->B,&rb)||!runs_of(u,t->D,&rd)) udf_error("Stream allocations could not be read.");
        size_t n=0;
        for(size_t i=0;i<t->cmp.count;i++){
            Diff *d=&t->cmp.diffs[i];
            const RunList *v=d->c.key=='B'?&rb:&rd;
            uint64_t s=d->c.spos/BS, p=d->c.vpos/BS, len=sectors(d->c.size);
            if(d->state==CHUNK_SSIF_ENCRYPTED) n+=chunk_decrypt(u->img,&rs,s,v,p,len);
            else if(d->state==CHUNK_VIEW_ENCRYPTED) n+=chunk_decrypt(u->img,v,p,&rs,s,len);
        }
        runs_free(&rs); runs_free(&rb); runs_free(&rd);
        rep->decrypted+=n;
        report_say(rep,"  * %s: %zu encrypted sectors replaced by their decrypted copy",S->name,n);
        if(t->fix==FIX_DECRYPT){ report_repair_kind(rep,t->stem,"Encrypted block repair"); return; }
    }

    size_t exS_count=0;
    Extent *exS=extents_of(u,S,&exS_count);

    if(t->fix&FIX_SSIF){
        report_repair_kind(rep,t->stem,"SSIF file table repair");
        size_t ecB,ecD;
        Extent *exB=extents_of(u,t->B,&ecB), *exD=extents_of(u,t->D,&ecD);
        if(!exB||!exD) udf_error("Valid view-file allocations could not be read.");
        ExtArr newS=build_ssif_from_views(exB,ecB,exD,ecD,t->cB,t->nB,t->cD,t->nD,t->cmp.order);
        rewrite(u,rep,S,&newS,eB+eD,S->alloc,counts_aed);
        free(newS.items); free(exB); free(exD); free(exS);
        return;
    }

    if(!exS) udf_error("SSIF allocation is not readable.");
    Layout l=interleave_layout(t->cB,t->nB,t->cD,t->nD,t->cmp.order);
    if(t->fix&FIX_REALIGN){
        ExtArr newS;
        if(build_aligned_ssif_extents(exS,exS_count,&l,&newS)){
            report_repair_kind(rep,t->stem,"SSIF extent alignment repair");
            rewrite(u,rep,S,&newS,S->info,S->alloc,counts_aed);
            free(exS); exS=newS.items; exS_count=newS.count;
        } else if(t->fix==FIX_REALIGN) udf_error("Cannot build chunk-aligned SSIF extents.");
    }
    if(t->fix&(FIX_BASE|FIX_DEP)) report_repair_kind(rep,t->stem,"Stream file table repair");
    if(t->fix&FIX_BASE){
        ExtArr e=build_view_from_ssif(exS,exS_count,&l,'B');
        rewrite(u,rep,t->B,&e,eB,S->alloc,counts_aed); free(e.items);
    }
    if(t->fix&FIX_DEP){
        ExtArr e=build_view_from_ssif(exS,exS_count,&l,'D');
        rewrite(u,rep,t->D,&e,eD,S->alloc,counts_aed); free(e.items);
    }
    if(t->fix&FIX_DECRYPT) report_repair_kind(rep,t->stem,"Encrypted block repair");
    free(l.items); free(exS);
}

/* ------------------------------------------------------------------ */
/* Diagnosis                                                           */
/* ------------------------------------------------------------------ */

/* Decides what is wrong with a pair. Sets t->fix and the severity, and returns
   the status text. "Cannot repair" texts leave t->fix at 0. */
static const char *diagnose(Udf *u,Options *opt,Report *rep,Todo *t,int okB,int okD,int okS,int *severity){
    Image *img=u->img;
    int known=layout_known(t->nB,t->nD);
    RunList rs,rb,rd; memset(&rs,0,sizeof(rs)); memset(&rb,0,sizeof(rb)); memset(&rd,0,sizeof(rd));
    const char *orders[2]={"DB","BD"};
    const char *status=NULL;
    /* Before a copy is given up for another, compare all of it. */
    int full=opt->apply||opt->full_check;
    *severity=SEV_BROKEN;
    if(!t->B||!t->D) return "Cannot repair. A stream file is missing.";
    if(okB) runs_of(u,t->B,&rb);
    if(okD) runs_of(u,t->D,&rd);
    if(okS) runs_of(u,t->S,&rs);

    if(!okS){
        if(!okB||!okD) status="Cannot repair. No complete data source.";
        else if(!known) status="Cannot repair. Unsupported asymmetric clip tables.";
        else if(t->S->info>t->B->info+t->D->info) status="Cannot repair. The SSIF is larger than its clips.";
        else if(!opt->no_data_check && (stream_view_at(img,&rb,0,runs_total(&rb))!='B' || stream_view_at(img,&rd,0,runs_total(&rd))!='D'))
            status="Cannot repair. The stream files do not hold the expected 3D views.";
        else {
            /* The chunk stored first on the disc comes first in the SSIF. */
            strcpy(t->cmp.order,opt->order[0]?opt->order:rd.items[0].sec<rb.items[0].sec?"DB":"BD");
            t->fix=FIX_SSIF;
            status="Needs repair.";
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
        if(!known){ status="Cannot repair. Unsupported asymmetric clip tables."; goto done; }
        for(int o=0;o<2 && !found;o++){
            if(opt->order[0] && strcmp(opt->order,orders[o])) continue;
            if(opt->no_data_check || check_order(img,&rs,t->cB,t->nB,t->cD,t->nD,orders[o])==1) found=orders[o];
        }
        if(!found){ status="Cannot repair. The SSIF does not hold both 3D views in a known order."; goto done; }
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
        else { aligned=1; report_say(rep,"   Note: a chunk is stored in two places; extents left as they are."); }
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
            if(worst!=CHUNK_SAME){ t->fix=0; status="Cannot repair. One stream file is incomplete and the SSIF does not match the other."; goto done; }
        }
        status="Needs repair.";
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
    if(t->cmp.count) report_say(rep,"   %zu chunk(s) are stored separately in the SSIF and the stream files.",t->cmp.count);
    /* Discs may store the last base chunks twice, once for 2D and once for
       3D playback, to shorten a jump. That is by design. */
    int authored=t->cmp.count==0 || (t->cmp.shared_b && !(copies&FIX_DEP));
    int layout=opt->skip_compat?0:realign|(authored?0:copies);
    if(count[CHUNK_CONFLICT]) status="Cannot repair. SSIF and stream files hold different data.";
    else if(count[CHUNK_BOTH_BAD]){ status="Cannot repair. Stream data is damaged in both copies."; *severity=SEV_LOST; }
    else if(count[CHUNK_SSIF_BAD]&&count[CHUNK_VIEW_BAD]) status="Cannot repair. SSIF and stream files are both damaged.";
    else if(count[CHUNK_SSIF_BAD]+count[CHUNK_VIEW_BAD] && count[CHUNK_SSIF_ENCRYPTED]+count[CHUNK_VIEW_ENCRYPTED])
        status="Cannot repair. Stream data is both damaged and encrypted.";
    else if(count[CHUNK_SSIF_ENCRYPTED]+count[CHUNK_VIEW_ENCRYPTED]) t->fix=FIX_DECRYPT|layout;
    else if(count[CHUNK_SSIF_BAD]) t->fix=FIX_SSIF;
    else if(count[CHUNK_VIEW_BAD]) t->fix=realign|badviews|layout;
    else {
        *severity=SEV_COMPAT;
        t->fix=layout;
        if(!realign && authored) status="OK";
        else if(!layout) status="Skipped. Compatibility difference only.";
    }
    if(!status) status="Needs repair.";
done:
    runs_free(&rs); runs_free(&rb); runs_free(&rd);
    return status;
}

/* The one dependent clip that belongs to an SSIF. Playlists can name several. */
static Clpi *choose_dependent(Report *rep,PairArr *pairs,ClpiArr *clpi,const char *stem,Clpi *base,Node *S,char *out,size_t outsize,const char **why){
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
    if(!fit && usable>1){ *why="Cannot repair. Several dependent clips, and none fits the SSIF."; return NULL; }
    if(!fit && !named){
        int n=0;
        for(size_t i=0;i<clpi->count;i++){
            Clpi *c=&clpi->items[i].c;
            if(strcasecmp(clpi->items[i].stem,stem)==0 || !c->sp || c->sp_count!=base->sp_count) continue;
            if(((uint64_t)base->pkts+c->pkts)*PKT==S->info){ fit=clpi->items[i].stem; n++; }
        }
        if(n!=1) fit=NULL;
        else report_say(rep,"   Dependent clip %s identified from packet counts.",fit);
    }
    if(!fit){ *why="Skipped. No dependent clip found."; return NULL; }
    snprintf(out,outsize,"%s",fit);
    return clpi_find(clpi,fit);
}

/* ------------------------------------------------------------------ */
/* Analysis                                                            */
/* ------------------------------------------------------------------ */

static int cmp_strp(const void *a,const void *b){ return strcmp(*(const char**)a,*(const char**)b); }

/* Defects outside the SSIF pairs. They have no second copy to repair from. */
static void check_clips(Udf *udf,DirList *streams,ClpiArr *clpi,PairArr *pairs,StrArr *ssif,Report *rep){
    int wrong=0,missing=0;
    for(size_t i=0;i<clpi->count;i++){
        const char *stem=clpi->items[i].stem;
        int in3d=0;
        for(size_t k=0;k<rep->pairs_count && !in3d;k++) in3d=!strcasecmp(rep->pairs[k].stem,stem)||!strcasecmp(rep->pairs[k].dstem,stem);
        if(in3d) continue;
        Node *n=load_m2ts(udf,streams,stem);
        if(!n) continue; /* discs do carry clip info without a stream */
        if(!node_ok(udf,n,(uint64_t)clpi->items[i].c.pkts*PKT)){ wrong++; report_say(rep,"   2D clip %s.m2ts does not match its clip info",stem); }
        node_free(n);
    }
    for(size_t i=0;i<pairs->count;i++){
        int found=0;
        for(size_t k=0;k<ssif->count && !found;k++) found=!strcasecmp(ssif->items[k],pairs->items[i].base);
        for(size_t k=0;k<i && !found;k++) found=!strcasecmp(pairs->items[k].base,pairs->items[i].base);
        if(!found){ missing++; report_say(rep,"   %s.ssif is missing",pairs->items[i].base); }
    }
    if(wrong) report_finding(rep,SEV_BROKEN,"%d 2D clip(s) are incomplete or do not match their clip info",wrong);
    if(missing) report_finding(rep,SEV_BROKEN,"%d SSIF file(s) that 3D playlists need are missing",missing);
}

static Report *analyse_iso(Udf *udf, Options *opt) {
    Report *rep = report_create(opt->chatty);
    rep->metadata_repaired = udf_repair_overlapping_metadata(udf, rep);
    if (udf->maps_count > 1 && udf->maps[1].kind == 1 && udf->maps[1].ext.count > 1)
        rep->metadata_fragmented = 1;

    Node *streams = udf_lookup_path(udf, "BDMV/STREAM");
    Node *ssifd = udf_lookup_path(udf, "BDMV/STREAM/SSIF");
    Node *clipd = udf_lookup_path(udf, "BDMV/CLIPINF");
    Node *pld = udf_lookup_path(udf, "BDMV/PLAYLIST");
    if(!streams || !ssifd || !clipd)
        udf_error("BDMV/STREAM, STREAM/SSIF or BDMV/CLIPINF not found. Is this a 3D Blu-ray?");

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
    size_t volatile playlists_count=0;
    if(pld){
        DirList pl_dir=udf_listdir(udf,pld);
        for(size_t volatile i=0;i<pl_dir.count;i++){
            if(!ends_with_ci(pl_dir.items[i].name,".MPLS")) continue;
            playlists_count++;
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

    rep->clips_scanned=clpi.count;
    rep->playlists_scanned=playlists_count;

    StrArr ssif_stems; memset(&ssif_stems,0,sizeof(ssif_stems));
    for(size_t i=0;i<ssif_dir.count;i++){
        if(ends_with_ci(ssif_dir.items[i].name,".SSIF")){
            char stem[64]; stem_of_name(ssif_dir.items[i].name,stem,sizeof(stem));
            for(char *p=stem;*p;p++) *p=(char)toupper((unsigned char)*p);
            sa_push(&ssif_stems,stem);
        }
    }
    qsort(ssif_stems.items,ssif_stems.count,sizeof(char*),cmp_strp);

    report_say(rep,"Scanned %zu clip info files; found %zu SSIF files and %zu 3D playlist pairs.",clpi.count,ssif_stems.count,pairs.count);
    report_say(rep,"");

    Todo *todos=NULL; size_t todo_count=0,todo_cap=0;

    for(size_t si=0;si<ssif_stems.count;si++){
        const char *stem=ssif_stems.items[si];
        report_say(rep,"\n== %s.ssif",stem);
        Clpi *basec=clpi_find(&clpi,stem);
        if(!basec || basec->sp_count==0){
            report_say(rep,"   No interleaving table in %s.clpi - skipped.",stem);
            report_pair_status(rep,stem,NULL,"Skipped. No interleaving table.",SEV_COMPAT);
            continue;
        }
        char ssifname[256]; snprintf(ssifname,sizeof(ssifname),"%s.SSIF",stem);
        DirEntry *sse=find_entry(&ssif_dir,ssifname);
        if(!sse) continue;
        Node *S=udf_load(udf,sse->ref,sse->lbn,sse->name);

        char dbuf[64]; dbuf[0]=0;
        const char *why=NULL;
        Clpi *depc=choose_dependent(rep,&pairs,&clpi,stem,basec,S,dbuf,sizeof(dbuf),&why);
        if(!depc){
            report_say(rep,"   %s",why);
            report_pair_status(rep,stem,NULL,why,SEV_BROKEN);
            if(why[0]=='C') rep->problems++;
            node_free(S);
            continue;
        }

        size_t nB=0,nD=0;
        uint64_t *cB=chunk_sizes(basec,&nB);
        uint64_t *cD=chunk_sizes(depc,&nD);
        if(nB!=nD) report_say(rep,"   Asymmetric clip tables (%zu base, %zu dependent chunks).",nB,nD);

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
            report_say(rep,"   Extent tables are invalid - skipped.");
            rep->problems++;
            report_pair_status(rep,stem,dbuf,"Cannot repair. Invalid extent tables.",SEV_BROKEN);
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

        report_say(rep,"   Base %s.m2ts (%llu bytes expected), Dependent %s.m2ts (%llu), SSIF %llu",
                   stem,(unsigned long long)eB,dbuf,(unsigned long long)eD,(unsigned long long)eS);
        const char *labs[3]={"Base m2ts","Dependent m2ts","SSIF"};
        Node *nodes[3]={B,D,S};
        int oks[3]={okB,okD,okS};
        for(int li=0;li<3;li++){
            if(!nodes[li]){
                report_say(rep,"   %-15s Missing",labs[li]);
            } else {
                char sz[64]; fmt_size(nodes[li]->info,sz,sizeof(sz));
                report_say(rep,"   %-15s %s (%llu bytes), %zu descriptor(s) %s",labs[li],sz,
                           (unsigned long long)nodes[li]->info,nodes[li]->ads.count,oks[li]?"OK":"<-- WRONG");
            }
        }
        report_say(rep,"");

        Todo t; memset(&t,0,sizeof(t));
        snprintf(t.stem,sizeof(t.stem),"%s",stem); snprintf(t.dstem,sizeof(t.dstem),"%s",dbuf);
        t.B=B; t.D=D; t.S=S; t.cB=cB; t.cD=cD; t.nB=(int)nB; t.nD=(int)nD;
        int severity=SEV_BROKEN;
        const char *status=diagnose(udf,opt,rep,&t,okB,okD,okS,&severity);
        report_say(rep,"   %s",status);
        report_pair_status(rep,stem,dbuf,status,severity);
        if(!t.fix){
            if(status[0]=='C') rep->problems++;
            todo_free(&t);
            continue;
        }
        if(todo_count==todo_cap){ todo_cap=todo_cap?todo_cap*2:16; todos=realloc(todos,todo_cap*sizeof(Todo)); if(!todos)udf_error("Out of memory."); }
        todos[todo_count++]=t;
    }

    if(todo_count) report_say(rep,"%s",opt->apply?"\nApplying Repairs:":"\nPlanned Repairs:");

    for(size_t volatile ti=0;ti<todo_count;ti++){
        Todo *t=&todos[ti];
        report_say(rep,"\n  * Clip Pair: %s.m2ts / %s.m2ts",t->stem,t->dstem);
        ImageSnap snap; image_snapshot(udf->img,&snap);
        ErrCtx *saved=g_err;
        ErrCtx local;
        int volatile failed=0; char emsg[1024]; emsg[0]=0;
        if(saved){
            g_err=&local;
            if(setjmp(local.jb)){ snprintf(emsg,sizeof(emsg),"%s",local.msg); failed=1; }
            else plan_pair(udf,rep,t);
            g_err=saved;
        } else {
            plan_pair(udf,rep,t);
        }
        if(!failed){
            free(snap.pending);
            report_pair_set_status(rep,t->stem,opt->apply?"Repaired.":"Can be repaired.");
        } else {
            report_say(rep,"   REFUSED: %s",emsg);
            rep->problems++;
            report_add_error(rep,"%s / %s: %s",t->stem,t->dstem,emsg);
            image_restore(udf->img,&snap);
            udf_refresh(udf);
            char st[512]; snprintf(st,sizeof(st),"Cannot repair. %s",emsg);
            report_pair_set_status(rep,t->stem,st);
        }
        todo_free(t);
    }
    free(todos);

    /* Growing the metadata moves the end of the image, so this comes last. */
    if(!opt->skip_compat) rep->anchors_repaired=udf_repair_end_anchors(udf);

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

static char *base_name(const char *path){
    const char *b=strrchr(path,'\\'); if(!b) b=strrchr(path,'/');
    return (char*)(b?b+1:path);
}

static const char *repair_label(Report *rep,const PairStatus *p){
    const char *l=report_repair_kind_get(rep,p->stem);
    return l?l:"File table repair";
}

/* Worst severity among everything that was found; -1 if the image is clean. */
static int worst_severity(Report *rep){
    int worst=-1;
    for(size_t i=0;i<rep->findings_count;i++) if(rep->findings[i].severity>worst) worst=rep->findings[i].severity;
    for(size_t i=0;i<rep->pairs_count;i++){
        PairStatus *p=&rep->pairs[i];
        if((report_pair_is_issue(p)||report_pair_is_blocking(p)) && p->severity>worst) worst=p->severity;
    }
    if((rep->metadata_repaired||rep->metadata_fragmented||rep->anchors_repaired) && worst<SEV_COMPAT) worst=SEV_COMPAT;
    return worst;
}

static void print_repairs(Report *rep,Options *opt,int severity,const char *title){
    int n=0;
    for(size_t i=0;i<rep->pairs_count;i++) if(report_pair_is_issue(&rep->pairs[i]) && rep->pairs[i].severity==severity) n++;
    if(!n) return;
    printf("%s: %d clip pair(s).\n",title,n);
    if(opt->chatty){
        for(size_t i=0;i<rep->pairs_count;i++){
            PairStatus *p=&rep->pairs[i];
            if(report_pair_is_issue(p) && p->severity==severity) printf("  %s / %s   %s\n",p->stem,p->dstem,repair_label(rep,p));
        }
        return;
    }
    char counts[1024]; report_format_repair_counts(rep,severity,"\n  ",counts,sizeof(counts));
    printf("  %s\n",counts);
}

static void print_single(const char *path,Image *img,Report *rep,Options *opt){
    if(opt->chatty) printf("\n");
    printf("%s (",base_name(path));
    char sz[64]; fmt_size(img->orig_size,sz,sizeof(sz)); printf("%s)\n",sz);
    printf("%zu clips, %zu playlists, %zu 3D clip pairs.\n\n",rep->clips_scanned,rep->playlists_scanned,rep->pairs_count);

    for(size_t i=0;i<rep->findings_count;i++)
        printf("%s: %s.\n",rep->findings[i].severity==SEV_LOST?"Unrecoverable":rep->findings[i].severity==SEV_BROKEN?"Broken":"Compatibility",rep->findings[i].text);
    for(size_t i=0;i<rep->findings_count;i++)
        if(rep->findings[i].severity==SEV_LOST){ printf("This image cannot be repaired; the disc has to be ripped again.\n"); break; }
    if(rep->metadata_repaired)
        printf("Metadata partition repair planned.\n");
    if(rep->anchors_repaired)
        printf("Volume anchor repair: %d anchor(s) at the end of the image are missing; some players need them.\n",rep->anchors_repaired);
    if(rep->metadata_fragmented)
        printf("Warning: fragmented metadata may be unsupported by some readers; automatic repair is unavailable.\n");
    print_repairs(rep,opt,SEV_BROKEN,"Broken, can be repaired");
    print_repairs(rep,opt,SEV_COMPAT,"Intact, but laid out in a way some players dislike");
    int blocking=report_blocking_count(rep);
    if(blocking && !opt->chatty) printf("Needs manual repair: %d clip pair(s). Use -chatty for details.\n",blocking);
    else if(blocking){
        printf("Pairs needing manual repair\n");
        for(size_t i=0;i<rep->pairs_count;i++){
            PairStatus *p=&rep->pairs[i];
            if(report_pair_is_blocking(p)) printf("  %s / %s   %s\n",p->stem,p->dstem[0]?p->dstem:"-----",p->status);
        }
    }
    if(worst_severity(rep)<0) printf("No problems found.\n");
    if(rep->plain_streams && !opt->realtime_streams)
        printf("Note: %zu stream file(s) lack the RealtimeFile type that Blu-ray discs use; -realtime-streams sets it.\n",rep->plain_streams);

    if(img->pending_count==0) printf("\nNo changes were made.\n");
    else if(!opt->apply && !rep->problems) printf("\nRun again with -apply to write the repairs.\n");
    else printf("\n");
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
        Options dry=*opt; dry.apply=0; dry.chatty=0;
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
    Image *img=image_open(path);
    Udf *udf=udf_create(img);
    Report *rep=analyse_iso(udf,opt);
    if(opt->realtime_streams) {
        size_t files=0, changed=set_realtime_stream_types(udf,&files,1);
        printf("\nRealtimeFile UDF type: %zu of %zu stream file(s) %s.\n",changed,files,changed?"will be updated":"already set");
    }
    FileMap *map=NULL;
    char msg[1024]="";
    if(img->pending_count && !rep->problems){
        map=verify_staged(path,udf,opt,rep,msg,sizeof(msg));
        if(!map) rep->problems++;
    }
    print_single(path,img,rep,opt);
    if(msg[0]) printf("%s\n",msg);

    int rc=rep->problems?1:0;
    if(opt->apply && rep->problems)
        printf("Repair blocked by unresolved errors; no changes were written.\n");
    else if(opt->apply && img->pending_count){
        printf("The planned changes were checked against the original image.\n");
        if(write_and_verify(path,opt,img,map,msg,sizeof(msg)))
            printf("Repairs written and verified.\n");
        else {
            printf("Verification after writing failed: %s.\nUse -undo to restore the image.\n",msg);
            rc=1;
        }
    }
    filemap_free(map);
    report_free(rep); udf_destroy(udf); image_close(img);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Folder / batch mode                                                 */
/* ------------------------------------------------------------------ */

typedef struct { int issues, failed; char status[1024]; } FolderResult;

static void add_text(char *buf,size_t size,const char *text){
    size_t used=strlen(buf);
    snprintf(buf+used,size-used,"%s%s",used?"; ":"",text);
}

/* Scans one image and, if asked to and possible, repairs it. */
static void process_image(const char *path,Options *opt,FolderResult *r){
    Options quiet=*opt; quiet.chatty=0;
    Image *img=image_open(path);
    Udf *udf=udf_create(img);
    Report *rep=analyse_iso(udf,&quiet);
    char what[768]="", counts[512], msg[1024]="";
    FileMap *map=NULL;
    if(img->pending_count && !rep->problems){
        map=verify_staged(path,udf,opt,rep,msg,sizeof(msg));
        if(!map) rep->problems++;
    }
    int blocking=report_blocking_count(rep);
    r->issues=report_issue_count(rep)+blocking+(int)rep->findings_count+!!rep->metadata_repaired+!!rep->metadata_fragmented+!!rep->anchors_repaired;
    for(size_t i=0;i<rep->findings_count;i++) add_text(what,sizeof(what),rep->findings[i].text);
    for(int s=SEV_LOST;s>=SEV_COMPAT;s--){
        report_format_repair_counts(rep,s,"; ",counts,sizeof(counts));
        if(!counts[0]) continue;
        if(s==SEV_COMPAT) add_text(what,sizeof(what),"Layout only:");
        size_t used=strlen(what);
        if(s==SEV_COMPAT) snprintf(what+used,sizeof(what)-used," %s",counts);
        else add_text(what,sizeof(what),counts);
    }
    if(rep->metadata_repaired) add_text(what,sizeof(what),"Metadata partition repair");
    if(rep->anchors_repaired) add_text(what,sizeof(what),"Volume anchor repair");
    if(rep->metadata_fragmented) add_text(what,sizeof(what),"Fragmented metadata needs review");
    if(blocking){ snprintf(counts,sizeof(counts),"%d clip pair(s) need manual repair",blocking); add_text(what,sizeof(what),counts); }
    if(msg[0]) add_text(what,sizeof(what),msg);

    int worst=worst_severity(rep);
    const char *verdict;
    if(worst<0 && !rep->problems){ verdict="Clean"; r->issues=0; }
    else if(worst==SEV_LOST) verdict="Unrecoverable";
    else if(!map) verdict=worst==SEV_COMPAT && !rep->problems?"Compatibility only, no repair available":"Not fixable";
    else if(!opt->apply) verdict=worst==SEV_COMPAT?"Compatibility only, fixable":"Fixable";
    else if(write_and_verify(path,&quiet,img,map,msg,sizeof(msg))) verdict="Fixed";
    else { verdict="Failed, use -undo"; add_text(what,sizeof(what),msg); r->failed=1; }
    if(opt->apply && (worst==SEV_LOST || rep->problems)) r->failed=1;
    snprintf(r->status,sizeof(r->status),"%s%s%s",verdict,what[0]?": ":"",what);
    filemap_free(map);
    report_free(rep); udf_destroy(udf); image_close(img);
}

static int try_process_image(const char *path,Options *opt,FolderResult *r,char *msg,size_t msgsize){
    ErrCtx *saved=g_err, local;
    volatile int ok=0;
    g_err=&local;
    if(!setjmp(local.jb)){ process_image(path,opt,r); ok=1; }
    g_err=saved;
    if(!ok) snprintf(msg,msgsize,"%s",local.msg);
    image_close_all(); /* an error leaves images open */
    return ok;
}

static int iso_name_cmp(const void *a,const void *b){ return strcmp(*(const char**)a,*(const char**)b); }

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

    if(opt->apply) printf("Fixing ISOs in %s\n\n",folder);

    int width=(int)strlen("ISO");
    for(size_t i=0;i<names.count;i++){ int l=(int)strlen(names.items[i]); if(l>width) width=l; }
    printf("%-*s  %6s  %s\n",width,"ISO","Issues","Status");
    char dashes[256]; int dn=width; if(dn>255) dn=255;
    memset(dashes,'-',(size_t)dn); dashes[dn]=0;
    printf("%s  %6s  %s\n",dashes,"------","----------------------------");

    int failed=0;
    for(size_t i=0;i<names.count;i++){
        const char *name=names.items[i];
        char path[4096]; snprintf(path,sizeof(path),"%s/%s",folder,name);
        FolderResult r; memset(&r,0,sizeof(r));
        char msg[1024];
        if(try_process_image(path,opt,&r,msg,sizeof(msg))){
            failed+=r.failed;
            if(r.issues || opt->show_all) printf("%-*s  %6d  %s\n",width,name,r.issues,r.status);
        } else {
            failed++;
            printf("%-*s  %6s  Error: %s\n",width,name,"--",msg);
        }
        fflush(stdout);
    }

    for(size_t i=0;i<names.count;i++) free(names.items[i]);
    free(names.items);
    return failed?1:0;
}
