#include "../wasm/surround_upmix_matrix.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RATE 48000
#define PI 3.14159265358979323846
static void ck(int v,const char*m){if(!v){fprintf(stderr,"FAIL: %s\n",m);exit(1);}}
static double energy(const float*x,int n){double e=0;for(int i=0;i<n;i++)e+=(double)x[i]*x[i];return e/n;}
static void sine(float*x,int n,double hz,double a){for(int i=0;i<n;i++)x[i]=(float)(a*sin(2*PI*hz*i/RATE));}
static void clear(float p[8][4800],int ch,int n){for(int c=0;c<ch;c++)memset(p[c],0,(size_t)n*sizeof(float));}
static void test_discard(void){
 enum{N=4800};float inbuf[8][N]={{0}},outbuf[8][N]={{0}};const float*in[8];float*out[8];
 for(int c=0;c<6;c++){in[c]=inbuf[c];out[c]=outbuf[c];}
 int src[]={2,3,4,5};for(int k=0;k<4;k++){clear(inbuf,6,N);clear(outbuf,6,N);sine(inbuf[src[k]],N,997,.5);SurroundUpmixMatrixState s;surround_matrix_init(&s,RATE);ck(surround_upmix_matrix_process(&s,in,6,0,1,out,6,SURROUND_MATRIX_5_1_BACK,N),"5.1 process failed");for(int c=0;c<6;c++)ck(energy(outbuf[c],N)<1e-12,"FC/LFE/BL/BR leaked into output");}
}
static void test_gain_and_lfe(void){
 enum{N=4800};float inbuf[8][N]={{0}},outbuf[8][N]={{0}};const float*in[8];float*out[8];for(int c=0;c<6;c++){in[c]=inbuf[c];out[c]=outbuf[c];}
 SurroundUpmixMatrixState s;surround_matrix_init(&s,RATE);sine(inbuf[0],N,60,.4);
 ck(surround_upmix_matrix_process(&s,in,6,0,1,out,6,SURROUND_MATRIX_5_1_BACK,N),"left-only process failed");
 ck(energy(outbuf[0],N)>.07,"FL passthrough gain incorrect");
 ck(energy(outbuf[1],N)<1e-12,"FR not silent for left-only signal");
 ck(energy(outbuf[2],N)>.008&&energy(outbuf[2],N)<.012,"centre coefficient incorrect");
 ck(energy(outbuf[4],N)>.015&&energy(outbuf[4],N)<.025,"surround k=0.5 incorrect");
 ck(energy(outbuf[3],N)>.005,"60 Hz signal missing from LFE");
 for(int c=0;c<6;c++)for(int i=0;i<N;i++)ck(fabsf(outbuf[c][i])<=1,"output clipped");
}
static void test_lowpass(void){
 enum{N=4800};float inbuf[8][N]={{0}},outbuf[8][N]={{0}};const float*in[8];float*out[8];for(int c=0;c<6;c++){in[c]=inbuf[c];out[c]=outbuf[c];}
 SurroundUpmixMatrixState lo,hi;surround_matrix_init(&lo,RATE);surround_matrix_init(&hi,RATE);sine(inbuf[0],N,60,.5);sine(inbuf[1],N,60,.5);
 ck(surround_upmix_matrix_process(&lo,in,6,0,1,out,6,SURROUND_MATRIX_5_1_BACK,N),"60 Hz failed");double le=energy(outbuf[3],N);
 clear(inbuf,6,N);clear(outbuf,6,N);sine(inbuf[0],N,1000,.5);sine(inbuf[1],N,1000,.5);
 ck(surround_upmix_matrix_process(&hi,in,6,0,1,out,6,SURROUND_MATRIX_5_1_BACK,N),"1 kHz failed");double he=energy(outbuf[3],N);
 ck(le>he*20,"120 Hz LFE low-pass attenuation insufficient");
}
static void test_71(void){
 enum{N=4800};float inbuf[8][N]={{0}},outbuf[8][N]={{0}};const float*in[8];float*out[8];for(int c=0;c<8;c++){in[c]=inbuf[c];out[c]=outbuf[c];}
 SurroundUpmixMatrixState s;surround_matrix_init(&s,RATE);sine(inbuf[0],N,400,.3);
 ck(surround_upmix_matrix_process(&s,in,8,0,1,out,8,SURROUND_MATRIX_7_1,N),"7.1 failed");
 for(int c=4;c<8;c++)ck(energy(outbuf[c],N)>.005,"7.1 surround mapping missing");
 ck(memcmp(outbuf[4],outbuf[6],N*sizeof(float))==0&&memcmp(outbuf[5],outbuf[7],N*sizeof(float))==0,"7.1 back/side mapping mismatch");
}
static void test_packet_continuity(void){
 enum{N=1440,B=240};float inbuf[2][N]={{0}},wholebuf[6][N]={{0}},splitbuf[6][N]={{0}};const float*in[2]={inbuf[0],inbuf[1]};float*whole[6],*split[6];for(int c=0;c<6;c++){whole[c]=wholebuf[c];split[c]=splitbuf[c];}
 sine(inbuf[0],N,60,.4);sine(inbuf[1],N,45,.2);SurroundUpmixMatrixState a,b;surround_matrix_init(&a,RATE);surround_matrix_init(&b,RATE);
 ck(surround_upmix_matrix_process(&a,in,2,0,1,whole,6,SURROUND_MATRIX_5_1_SIDE,N),"whole process failed");
 for(int off=0;off<N;off+=B){const float*pi[2]={inbuf[0]+off,inbuf[1]+off};float*po[6];for(int c=0;c<6;c++)po[c]=splitbuf[c]+off;ck(surround_upmix_matrix_process(&b,pi,2,0,1,po,6,SURROUND_MATRIX_5_1_SIDE,B),"packet process failed");}
 for(int c=0;c<6;c++)ck(memcmp(wholebuf[c],splitbuf[c],N*sizeof(float))==0,"biquad state discontinuity at packet boundary");
}
int main(void){test_discard();test_gain_and_lfe();test_lowpass();test_71();test_packet_continuity();puts("PASS: matrix gain, channel isolation, 5.1/7.1 and biquad continuity");return 0;}
