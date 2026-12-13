#ifndef MOONLIGHT_SURROUND_UPMIX_MATRIX_H
#define MOONLIGHT_SURROUND_UPMIX_MATRIX_H
#include <math.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum SurroundMatrixLayout { SURROUND_MATRIX_5_1_BACK=0, SURROUND_MATRIX_5_1_SIDE=1, SURROUND_MATRIX_7_1=2 } SurroundMatrixLayout;
typedef struct SurroundMatrixBiquad { float b0,b1,b2,a1,a2,x1,x2,y1,y2; } SurroundMatrixBiquad;
typedef struct SurroundUpmixMatrixState { SurroundMatrixBiquad lfe; float surround_gain; int sample_rate; } SurroundUpmixMatrixState;
static inline void surround_matrix_init(SurroundUpmixMatrixState* s,int rate) {
 const double pi=3.14159265358979323846, fc=120.0, q=0.70710678118654752440;
 const double w=2.0*pi*fc/(double)rate, c=cos(w), a=sin(w)/(2.0*q), a0=1.0+a;
 s->lfe.b0=(float)(((1.0-c)*0.5)/a0); s->lfe.b1=(float)((1.0-c)/a0);
 s->lfe.b2=s->lfe.b0; s->lfe.a1=(float)((-2.0*c)/a0); s->lfe.a2=(float)((1.0-a)/a0);
 s->lfe.x1=s->lfe.x2=s->lfe.y1=s->lfe.y2=0.0f; s->surround_gain=0.5f; s->sample_rate=rate;
}
static inline float surround_matrix_limit(float x) { if(!isfinite(x))return 0.0f; if(x>1.0f)return 1.0f; if(x< -1.0f)return -1.0f; return x; }
static inline float surround_matrix_lfe(SurroundMatrixBiquad* f,float x) {
 const float y=f->b0*x+f->b1*f->x1+f->b2*f->x2-f->a1*f->y1-f->a2*f->y2;
 f->x2=f->x1; f->x1=x; f->y2=f->y1; f->y1=y; return y;
}
/* Planar FLTP buffers. Only input FL/FR are read; caller owns/preallocates all planes.
 * Output order: 5.1(back) FL FR FC LFE BL BR; 5.1(side) FL FR FC LFE SL SR;
 * 7.1 FL FR FC LFE BL BR SL SR. State persists across calls. */
static inline int surround_upmix_matrix_process(SurroundUpmixMatrixState* s,
 const float* const* in,int in_ch,int fl,int fr,float* const* out,int out_ch,
 SurroundMatrixLayout layout,int samples) {
 int sl,sr;
 if(!s||!in||!out||samples<0||in_ch<2||fl<0||fr<0||fl>=in_ch||fr>=in_ch||s->sample_rate<=0)return 0;
 if(layout==SURROUND_MATRIX_7_1&&out_ch==8){sl=4;sr=5;}
 else if((layout==SURROUND_MATRIX_5_1_BACK||layout==SURROUND_MATRIX_5_1_SIDE)&&out_ch==6){sl=4;sr=5;}
 else return 0;
 if(!in[fl]||!in[fr])return 0;
 for(int c=0;c<out_ch;c++)if(!out[c])return 0;
 for(int i=0;i<samples;i++){
  const float l=in[fl][i],r=in[fr][i],sum=l+r,diff=l-r;
  out[0][i]=surround_matrix_limit(l); out[1][i]=surround_matrix_limit(r);
  out[2][i]=surround_matrix_limit(0.7071067811865475f*(sum*0.5f));
  out[3][i]=surround_matrix_limit(surround_matrix_lfe(&s->lfe,sum));
  out[sl][i]=surround_matrix_limit(s->surround_gain*diff);
  out[sr][i]=surround_matrix_limit(s->surround_gain*diff);
  if(layout==SURROUND_MATRIX_7_1){out[6][i]=out[4][i];out[7][i]=out[5][i];}
 }
 return 1;
}
#ifdef __cplusplus
}
#endif
#endif
