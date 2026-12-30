// kwl-gen: real-time click generator for the guest audio latency test
// usage: kwl-gen SECONDS | pacat --raw --format=s16le --rate=48000 --channels=2 --latency-msec=50
// writes 10 ms of s16le stereo every 10 ms by CLOCK_MONOTONIC; one full-scale
// click per second, and a "GEN n" line on the console at the moment it is written.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
static uint64_t now_ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000ull+t.tv_nsec;}
int main(int argc,char**argv){
  int secs = argc>1?atoi(argv[1]):30; int burst = argc>2;
  int con = open("/dev/hvc0", O_WRONLY|O_NOCTTY);
  int16_t buf[480*2]; uint64_t t0=now_ns(); uint64_t next=t0; int n=0;
  for(int chunk=0; chunk<secs*100; chunk++){
    memset(buf,0,sizeof buf);
    if(chunk%100==0){ buf[0]=32000; buf[1]=32000; buf[2]=-32000; buf[3]=-32000; }
    // wait until this chunk's slot
    if(!burst) while(now_ns()<next){ struct timespec ts={0,1000000}; nanosleep(&ts,0); }
    if(!burst && chunk%100==0 && con>=0){ char l[64]; int k=snprintf(l,sizeof l,"GEN %d\r\n",++n); (void)!write(con,l,k); }
    if(write(1,buf,sizeof buf)<0) return 1;
    // burst mode: stamp when the click chunk has been accepted by the pipe
    if(burst && chunk%100==0 && con>=0){ char l[64]; int k=snprintf(l,sizeof l,"GEN %d\r\n",++n); (void)!write(con,l,k); }
    next+=10000000ull;
  }
  return 0;
}
