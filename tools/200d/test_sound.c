/* The real sound.h and MOV tables, with a made-up ring and clock.
 * Usage: test_sound FRAME.jpg WIDTH OUTPUT.MOV [stall of the card, ms] */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define MIN(a,b) ((a)<(b)?(a):(b))
#define MAX(a,b) ((a)>(b)?(a):(b))
#define RING 0x4dec0000u
#define RSIZE 0xbb800u
static uint64_t us = 5000000, made; static uint64_t t_on; static int running;
static int16_t *ring;
/* the number of each sample, low half on the left and high half on the right */
static void run_to(uint64_t t){ if(running){ uint64_t want=(t-t_on)*48/1000; for(;made<want;made++){ uint32_t i=made%(RSIZE/4); ring[i*2]=(int16_t)made; ring[i*2+1]=(int16_t)(made>>16); } } us=t; }
static uint32_t MEM_(uint32_t a){ if(a==0xd8000000u) return running?8:0; return RING+(made*4)%RSIZE; }
#define MEM(a) MEM_(a)
#define get_us_clock() ((uint32_t)us)
#define cli() 0
#define sei(x) (void)(x)
#define msleep(n) run_to(us+(n)*1000)
#define __mem_malloc(n,f,a,b) malloc(n)
#define MEM_DMA 1
#define FIO_WriteFile(f,p,n) ((int)fwrite(p,1,n,f))
#include "sound_host.h"
static int video_mode_fps = 24;
struct mj_frame { uint32_t number, size, offset; };
static struct mj_frame mj_frames[12000];
static int mj_width = 1728, mj_height = 2048;
#define MJ_CLIP_MAX 12000
#include "mov_host.h"
int main(int c,char**v){
  ring=calloc(1,RSIZE);
  static uint8_t jpg[4<<20], block[MJ_TABLES_MAX]; FILE*j=fopen(v[1],"rb"); int n=fread(jpg,1,sizeof jpg,j);
  int stall=c>4?atoi(v[4]):0;
  running=1; t_on=us; msleep(37); snd_ring=RING; snd_size=RSIZE; snd_buffer=(uint8_t*)malloc(SND_HEAD+SND_CHUNK)+SND_HEAD; snd_last=snd_place(); snd_last_us=us; snd_on=1; uint64_t made0=made;
  msleep(300); FILE*f=fopen(v[3],"wb"); mj_write_head(f,block,0); uint32_t pos=4096; int frames=0; uint64_t first=0; int begun=0;
  for(int k=0;k<600;k++){ run_to(us+41708); if(k==300&&stall) msleep(stall); if(!frames) first=us;
    mj_frames[frames].number=k+(k>=300?stall/42:0); mj_frames[frames].size=n; mj_frames[frames].offset=pos; int s=(n+0xfff)&~0xfff; fwrite(jpg,1,s,f); pos+=s; frames++;
    if(k==4){ snd_begin(first-41708); begun=1; } if(begun){int b=snd_write_some(f,pos,0,0); pos+=b;} }
  uint32_t end=mj_sound_bytes(frames);
  /* the last frames take 8 more seconds to write */
  for(int k=0;k<80;k++){ msleep(100); int b=snd_write_some(f,pos,end,0); pos+=b; }
  for(int b;(b=snd_write_some(f,pos,end,1))>0;)pos+=b;
  int64_t want=(int64_t)(first-41708-t_on)*48/1000-(int64_t)made0;
  printf("first sample %d, expected %lld; sound %u bytes, expected %u, %d pieces\n",snd_from/4,(long long)want,snd_taken,end,snd_chunks);
  /* are the samples in the file complete and in order? */
  int size=mj_tables(block,frames); fwrite(block,1,size,f); fseek(f,0,0); mj_write_head(f,block,pos-4096); fclose(f);
  f=fopen(v[3],"rb"); uint32_t at=snd_from/4+made0, bad=0,left=snd_taken; static int16_t b[SND_CHUNK/2];
  for(int k=0;k<snd_chunks;k++){ int m=MIN(left,SND_CHUNK); fseek(f,snd_offsets[k],0); fread(b,1,m,f); for(int i=0;i<m/4;i++,at++) if((uint16_t)b[i*2]!=(uint16_t)at||(uint16_t)b[i*2+1]!=(uint16_t)(at>>16)) bad++; left-=m; }
  printf("%u wrong samples, tables %d bytes\n",bad,size); return bad&&!stall; }
