/* JPEG baseline 解码（实验性）。
 * 硬件在 0x1F76 上 jpeg_support=1，厂商栈可解；本实现按 Hantro G1 参考序列编程，
 * 通过环境变量枚举几处不确定项（DEC_MODE / 表字节交换 / 流字节交换）。 */
#ifndef MWV207_DEC_JPEG_H
#define MWV207_DEC_JPEG_H

#include "pipe/p_video_state.h"
#include "mwv207_video_dec.h"
#include "mwv207_video_reg_buf.h"

struct mwv207_jpeg_desc {
   uint32_t width, height;
   uint32_t num_components;
   struct { uint8_t id, hs, vs, qs; } comp[3];
   uint8_t  qload[4];
   uint8_t  qtab[4][64];
   uint8_t  hload[2];
   uint8_t  dc_cnt[2][16], dc_val[2][12];
   uint8_t  ac_cnt[2][16], ac_val[2][162];
   uint8_t  dc_sel[3], ac_sel[3];
   uint32_t restart_interval;
   uint32_t ecs_offset;
};

struct mwv207_video_decoder;
struct mwv207_video_dec;

struct mwv207_jpeg_state {
   struct mwv207_video_buffer *aux;      /* 544 B QP/AC/DC 表 */
   struct mwv207_video_buffer *stream;   /* ECS 副本 */
   uint32_t stream_size;
   struct mwv207_video_buffer *out;      /* 平铺 NV12 解码输出面 */
   uint32_t out_size;
   uint32_t width, height;
};

void mwv207_dec_jpeg_get_msg(struct mwv207_video_decoder *decoder,
                             const struct pipe_mjpeg_picture_desc *desc);
void mwv207_dec_jpeg_set_regs(struct mwv207_video_decoder *decoder,
                              struct pipe_video_buffer *target);
void mwv207_dec_jpeg_destroy_state(struct mwv207_video_dec *dec);

#endif
