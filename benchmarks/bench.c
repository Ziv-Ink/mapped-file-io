// Standalone benchmark. Include the instrumented copy to expose the same
// inlining opportunities on every platform. Fixtures are always synthetic.
#ifndef _WIN32
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#endif
#include <stdint.h>
static uint64_t clock_ns(void);
static uint64_t flush_time, plan_time;
#include "engine.inc"
#include <inttypes.h>
#ifdef _WIN32
#include <io.h>
#include <share.h>
static uint64_t frequency;
#else
#include <time.h>
#endif
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"line %d: %s (errno=%d)\n",__LINE__,#x,errno); exit(1); } } while (0)

static uint64_t clock_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    uint64_t n=(uint64_t)t.QuadPart;
    return (n/frequency)*1000000000 + (n%frequency)*1000000000/frequency;
#elif defined(__APPLE__)
    // Darwin's CLOCK_MONOTONIC rounded sub-microsecond trials to zero.
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec t;
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC,&t));
    return (uint64_t)t.tv_sec*1000000000 + t.tv_nsec;
#endif
}
#include "fixture.h"
enum { unit=1024*1024, max_size=20*unit, max_jobs=4096 };
enum kind { read_sorted, read_random, sorted_write, shuffled_write, overlapping, mixed_write, large_write };
enum method { stdio_one, stdio_pair, growth, reserve_once, reuse_batch, reserve_reuse, methods };
static const char *labels[]={"stdio","stdio_dual","growth","reserve","reuse","reserve_reuse"};
static const char *patterns[]={"read_sorted","read_shuffled","sorted","shuffled","overlap","mixed","large"};
static uint8_t reference[max_size], actual[max_size], payload[max_size];
static size_t offsets[max_jobs];
static record32 received[max_jobs], expected[max_jobs];
typedef struct {
    char src[128], bak[512];
    FILE *in,*copy;
    mapped_file *file;
    mapped_read_batch reads;
    mapped_edit_batch edits;
    enum method method;
    bool writes,keep,ready;
} sample;

static void sync_stream(FILE *stream) {
    uint64_t t=clock_ns();
    REQUIRE(!fflush(stream));
#ifdef _WIN32
    REQUIRE(!_commit(_fileno(stream)));
#else
    REQUIRE(!fsync(fileno(stream)));
#endif
    flush_time+=clock_ns()-t;
}
static void seed_file(const char *path,size_t size) {
    FILE *f=fopen(path,"wbx");
    REQUIRE(f && fwrite(reference,1,size,f)==size);
    sync_stream(f);
    REQUIRE(!fclose(f));
}
static void verify_file(const char *path,size_t size) {
#ifdef _WIN32
    FILE *f=_fsopen(path,"rb",_SH_DENYNO);
#else
    FILE *f=fopen(path,"rb");
#endif
    REQUIRE(f && fread(actual,1,size,f)==size && fgetc(f)==EOF && !ferror(f) && !fclose(f));
    REQUIRE(!memcmp(actual,reference,size));
}
static void open_session(sample *s) {
    if (s->method>=growth) {
        REQUIRE(!mapped_file_open(&s->file,s->src,s->writes?s->bak:nullptr));
    } else {
        s->in=fopen(s->src,s->writes?"r+b":"rb");
        REQUIRE(s->in);
        if (s->method==stdio_pair) {
            s->copy=fopen(s->bak,"r+b");
            REQUIRE(s->copy);
        }
    }
}
static void close_session(sample *s) {
    if (s->method>=growth) REQUIRE(!mapped_file_close(s->file,false));
    else {
        REQUIRE(!fclose(s->in));
        if (s->copy) REQUIRE(!fclose(s->copy));
    }
    s->file=nullptr;
    s->in=s->copy=nullptr;
}
static void seek_at(FILE *f,size_t off) {
    REQUIRE(!fseek(f,(long)off,SEEK_SET));
}
static void regular_write(FILE *f,enum kind k,size_t count,size_t block) {
    if (k==mixed_write) {
        // Insert four bytes, then remove four original bytes at +16.
        // Each affected record stays 32 bytes long.
        seek_at(f,0);
        REQUIRE(fread(actual,width,count,f)==count);
        for (size_t i=0;i<count;i++) {
            uint8_t *p=actual+width*i;
            memmove(p+4,p,16);
            memcpy(p,payload+width*i,4);
        }
        seek_at(f,0);
        REQUIRE(fwrite(actual,width,count,f)==count);
    } else {
        size_t cursor=SIZE_MAX;
        for (size_t i=0;i<count;i++) {
            if (cursor!=offsets[i]) seek_at(f,offsets[i]);
            REQUIRE(fwrite(payload+i*block,1,block,f)==block);
            cursor=offsets[i]+block;
        }
    }
    sync_stream(f);
}
static void trial(sample *s,enum kind k,size_t n,size_t size,unsigned threads,unsigned round,unsigned slot) {
    size_t block=k==large_write?size:width;
    unsigned repeats=1;
#ifdef __APPLE__
    // A retained one-record fread can finish within one timer tick.
    if (s->keep && !s->writes && n==1) repeats=32;
#endif
    if (!s->writes) memset(received,0xff,repeats*n*sizeof *received);
    bool reserve=s->method==reserve_once || (s->method==reserve_reuse && !s->ready);
    uint64_t submit=0;
    flush_time=plan_time=0;
    uint64_t begin=clock_ns();
    for (unsigned rep=0;rep<repeats;rep++) {
        record32 *dest=received+rep*n;
        if (!s->keep) open_session(s);
        if (s->method>=growth) {
            uint64_t t=clock_ns();
            if (s->writes) {
                if (reserve) REQUIRE(!mapped_edit_batch_reserve(&s->edits,k==mixed_write?2*n:n,n*(k==mixed_write?4:block)));
                for (size_t i=0;i<n;i++) {
                    if (k==mixed_write) {
                        REQUIRE(!mapped_edit_batch_add_insert(&s->edits,offsets[i],payload+i*block,4));
                        REQUIRE(!mapped_edit_batch_add_erase(&s->edits,offsets[i]+16,4));
                    } else REQUIRE(!mapped_edit_batch_add_overwrite(&s->edits,offsets[i],payload+i*block,block));
                }
                submit+=clock_ns()-t;
                REQUIRE(!mapped_file_execute_edit_batch(s->file,&s->edits));
            } else {
                if (reserve) REQUIRE(!mapped_read_batch_reserve(&s->reads,n,n*sizeof(mapped_read_args_copy_block)));
                for (size_t i=0;i<n;i++)
                    REQUIRE(!MAPPED_READ_BATCH_ADD_CALLBACK(&s->reads,copy_block,offsets[i],dest+i));
                submit+=clock_ns()-t;
                REQUIRE(!mapped_file_execute_read_batch(s->file,&s->reads,0,threads));
            }
        } else if (s->writes) {
            if (s->copy) regular_write(s->copy,k,n,block);
            regular_write(s->in,k,n,block);
        } else {
            size_t cursor=SIZE_MAX;
            for (size_t i=0;i<n;i++) {
                if (cursor!=offsets[i]) seek_at(s->in,offsets[i]);
                REQUIRE(fread(dest[i].bytes,1,width,s->in)==width);
                cursor=offsets[i]+width;
            }
        }
        if (!s->keep) close_session(s);
        if (s->method==reserve_reuse) reserve=false;
    }
    uint64_t elapsed=clock_ns()-begin;
    s->ready=true;
    REQUIRE(elapsed>=submit+plan_time+flush_time);
    if (s->writes) {
        REQUIRE(flush_time);
        verify_file(s->src,size);
        if (s->method!=stdio_one) verify_file(s->bak,size);
    } else {
        for (unsigned rep=0;rep<repeats;rep++)
            REQUIRE(same_records(received+rep*n,expected,n));
    }
    if (round) printf("%s,%zu,%zu,%u,%s,%s,%u,%u,%"PRIu64",%"PRIu64",%"PRIu64",%"PRIu64"\n",
        patterns[k],n,size,threads,s->keep?"keep":"open",labels[s->method],round,slot,
        submit/repeats,plan_time/repeats,flush_time/repeats,elapsed/repeats);
}
static unsigned rotation;
static void group(enum kind k,size_t n,unsigned threads,bool keep,const char *dir) {
    bool wr=k>=sorted_write, big=k==large_write;
    size_t size=big?max_size:unit;
    unsigned ids[]={0,1,2,3,4,5}, count=6;
    if (!wr) { ids[1]=5; count=5; }
    if (big) { ids[3]=5; count=4; }
    unsigned rounds=wr?count:10;
    sample cases[methods]={0};
    make_records(reference,size,0);
    size_t next = 3 % n;
    for (size_t i=0;i<n;i++) {
        size_t j=(k==read_random || k==shuffled_write || k==overlapping)?(2539*i+3)%n:i;
        offsets[i]=k==overlapping?(j%(n/2))*16:j*width;
        // Check the permutation with a separate, incremental offset calculation.
        size_t index=(k==read_random || k==shuffled_write || k==overlapping)?next:i;
        size_t at=k==overlapping?(index%(n/2))*16:index*width;
        REQUIRE(at==offsets[i] && at<=size-width);
        if (!wr) memcpy(expected[i].bytes,reference+at,width);
        next=(next+2539)%n;
    }
    for (unsigned i=0;i<count;i++) {
        sample *s=cases+i;
        s->method=(enum method)ids[i]; s->writes=wr; s->keep=keep;
        s->reads.reuse=s->edits.reuse=s->method>=reuse_batch;
        snprintf(s->src,sizeof s->src,"trial-%u.bin",(i+rotation)%count);
        int len=snprintf(s->bak,sizeof s->bak,"%s/trial-%u.bak",dir,(i+rotation)%count);
        REQUIRE(len>0 && (size_t)len<sizeof s->bak);
        seed_file(s->src,size);
        if (wr && s->method!=stdio_one) seed_file(s->bak,size);
        if (keep) open_session(s);
    }
    for (unsigned r=0;r<=rounds;r++) {
        if (wr) {
            size_t bytes=big?size:n*width;
            make_records(payload,bytes,r+1);
            for(size_t i=0;i<n;i++) {
                uint8_t *p=reference+offsets[i];
                if(k==mixed_write) memmove(p+4,p,16);
                memcpy(p,payload+i*width,k==mixed_write?4:big?size:width);
            }
        }
        for(unsigned slot=0;slot<count;slot++) {
            unsigned shift=slot%2?(slot+1)/2:count-slot/2;
            unsigned i=(r+shift+rotation)%count;
            trial(cases+i,k,n,size,threads,r,slot);
        }
    }
    for(unsigned i=0;i<count;i++) {
        sample *s=cases+i;
        if(keep) close_session(s);
        mapped_read_batch_free(&s->reads);
        mapped_edit_batch_free(&s->edits);
        REQUIRE(!remove(s->src));
        if(wr && s->method!=stdio_one) REQUIRE(!remove(s->bak));
    }
    ++rotation;
    fprintf(stderr,"checked %s %zu %u %s\n",patterns[k],n,threads,keep?"keep":"open");
    fflush(stdout);
}
static void check_verifier(void) {
    make_records(reference,max_jobs*width,0);
    make_records(payload,max_jobs*width,1);
    for (size_t i=0;i<max_jobs;i++) {
        size_t at=i*width;
        memcpy(expected[i].bytes,reference+at,width);
        REQUIRE(!copy_block(reference,max_jobs*width,at,received+i));
        REQUIRE(memcmp(reference+at,payload+at,4));
    }
    REQUIRE(same_records(received,expected,max_jobs));
    received[0]=received[1024]; // Identical records under the old fixture.
    REQUIRE(!same_records(received,expected,max_jobs));
    received[0]=expected[0];
    received[0].bytes[0]=1;
    ++expected[0].bytes[1]; // A different record with the same byte sum.
    REQUIRE(!same_records(received,expected,max_jobs));
    received[0]=expected[0];
    received[max_jobs-1].bytes[width-1]^=1;
    REQUIRE(!same_records(received,expected,max_jobs));
    REQUIRE(copy_block(reference,width,1,received)==MAPPED_FILE_INVALID_ARGUMENT);
    puts("PASS wrong offset, equal sum, changed last byte, bounds and generations");
}

int main(int argc,char **argv) {
    REQUIRE(argc==2);
    if (!strcmp(argv[1],"--self-test")) { check_verifier(); return 0; }
#ifdef _WIN32
    LARGE_INTEGER freq;
    REQUIRE(QueryPerformanceFrequency(&freq));
    frequency=freq.QuadPart;
#endif
    REQUIRE(!mapped_file_executor_set_single_instance());
    puts("pattern,records,size,participants,session,method,round,slot,submit_ns,plan_ns,flush_ns,total_ns");
    for (unsigned keep=0;keep<2;keep++) {
        for (unsigned k=read_sorted;k<=read_random;k++)
            for (unsigned n=1;n<=4096;n*=8) {
                group((enum kind)k,n,1,keep,argv[1]);
                if(n>=64) group((enum kind)k,n,4,keep,argv[1]);
            }
        for (unsigned k=sorted_write;k<=mixed_write;k++) {
            group((enum kind)k,64,1,keep,argv[1]);
            group((enum kind)k,4096,1,keep,argv[1]);
        }
        group(large_write,1,1,keep,argv[1]);
    }
    REQUIRE(!mapped_file_executor_shutdown());
}
