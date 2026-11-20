/* JPEG baseline 硬解（实验实现）。
 *
 * 参考 mainline Hantro G1 的 hantro_g1_jpeg_dec.c（ST 的 v6.6-stm32mp 分支，
 * 已取回到 ~/ref-kernel/verisilicon/）。JM 的寄存器与 G1 同构，差别在地址寄存器
 * 是"MSB 在前"、以及表字节交换由 DEC_TAB_SWAP 硬件完成。
 *
 * 几处语义不确定，用环境变量枚举：
 *   MWV207_JPEG_DECMODE   DEC_MODE（默认 3，G1 的 JPEG）
 *   MWV207_JPEG_TABSWAP   覆盖 JMDEC_DEC_TAB_SWAP（默认不覆盖，走 common config）
 *   MWV207_JPEG_STRMSWAP  覆盖 JMDEC_DEC_STRM_SWAP（默认不覆盖）
 *   MWV207_JPEG_PJPEG=1   置 PJPEG_E / LAST_SCAN_E / INTERLEAVED_E
 *   MWV207_JPEG_AUXSWAB=1 辅助表自己按 32 位交换（G1 行为，避免双重交换）
 *   MWV207_JPEGDUMP=1     打印寄存器与几何
 */
#include "mwv207_dec_jpeg.h"
#include "mwv207_video_decoder.h"
#include "mwv207_dec_ppu.h"
#include "mwv207_video_dec.h"
#include "mwv207_video_buffer.h"
#include "util/crc32.h"
#include "util/macros.h"
#include "util/u_debug.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 流缓冲尾部零填充：吸收 128 对齐导致的越界 MCU 读 */
#define JPEG_STREAM_PAD (8u * 1024u)

/* Huffman 快表位数（§11.43.6）。补零要把整帧 ECS 解一遍再重发，最快的码字
 * 用查表一次拿走；更长的码字（JPEG 允许到 16 位）才退回逐位比较。 */
#define JPEG_HUFF_LUT_BITS 10

#define JPEG_AUX_SIZE 544
#define JPEG_AC_SIZE  162
#define JPEG_DC_SIZE  12

static const uint8_t jpeg_zigzag[64] = {
    0,  1,  8, 16,  9,  2,  3, 10,
   17, 24, 32, 25, 18, 11,  4,  5,
   12, 19, 26, 33, 40, 48, 41, 34,
   27, 20, 13,  6,  7, 14, 21, 28,
   35, 42, 49, 56, 57, 50, 43, 36,
   29, 22, 15, 23, 30, 37, 44, 51,
   58, 59, 52, 45, 38, 31, 39, 46,
   53, 60, 61, 54, 47, 55, 62, 63
};

void
mwv207_dec_jpeg_get_msg(struct mwv207_video_decoder *decoder,
                        const struct pipe_mjpeg_picture_desc *desc)
{
   struct mwv207_jpeg_desc *d = &decoder->picture_desc.jpeg;
   const uint8_t *p, *end;
   uint32_t i, n;

   memset(d, 0, sizeof(*d));
   /* 必须显式设置，否则 mwv207_9200_video_dec_picture() 的分发链认不出
    * JPEG，不会调用 mwv207_dec_jpeg_set_regs()。 */
   decoder->video_format = MWV207_VIDEO_FORMAT_JPEG;
   d->width  = desc->picture_parameter.picture_width;
   d->height = desc->picture_parameter.picture_height;
   d->num_components = MIN2(desc->picture_parameter.num_components, 3);

   for (i = 0; i < d->num_components; i++) {
      d->comp[i].id = desc->picture_parameter.components[i].component_id;
      d->comp[i].hs = desc->picture_parameter.components[i].h_sampling_factor;
      d->comp[i].vs = desc->picture_parameter.components[i].v_sampling_factor;
      d->comp[i].qs = desc->picture_parameter.components[i].quantiser_table_selector;
   }
   for (i = 0; i < 4; i++) {
      d->qload[i] = desc->quantization_table.load_quantiser_table[i];
      memcpy(d->qtab[i], desc->quantization_table.quantiser_table[i], 64);
   }
   for (i = 0; i < 2; i++) {
      d->hload[i] = desc->huffman_table.load_huffman_table[i];
      memcpy(d->dc_cnt[i], desc->huffman_table.table[i].num_dc_codes, 16);
      memcpy(d->ac_cnt[i], desc->huffman_table.table[i].num_ac_codes, 16);
      /* Mesa 的 VAHuffmanTableBufferJPEGBaseline 只填 sum(count) 个值，其余
       * 字节是未初始化的栈内容。硬件表是按固定 162/12 字节读取的，尾部必须
       * 补 0，否则会按垃圾值建 Huffman 表、解码立刻报 STRM_CORRUPTED。 */
      memset(d->dc_val[i], 0, 12);
      memset(d->ac_val[i], 0, 162);
      memcpy(d->dc_val[i], desc->huffman_table.table[i].dc_values,
             MIN2((uint32_t)desc->huffman_table.table[i].num_dc_codes[0], 12u) >= 12 ? 12u : 12u);
      memcpy(d->ac_val[i], desc->huffman_table.table[i].ac_values, 162);
      {   /* 只保留前 sum(num_ac_codes) 个，其余清零 */
         uint32_t k, n = 0;
         for (k = 0; k < 16; k++)
            n += desc->huffman_table.table[i].num_ac_codes[k];
         memset((uint8_t *)d->ac_val[i] + MIN2(n, 162u), 0, 162 - MIN2(n, 162u));
         n = 0;
         for (k = 0; k < 16; k++)
            n += desc->huffman_table.table[i].num_dc_codes[k];
         memset((uint8_t *)d->dc_val[i] + MIN2(n, 12u), 0, 12 - MIN2(n, 12u));
      }
   }
   for (i = 0; i < MIN2(desc->slice_parameter.num_components, 3); i++) {
      d->dc_sel[i] = desc->slice_parameter.components[i].dc_table_selector;
      d->ac_sel[i] = desc->slice_parameter.components[i].ac_table_selector;
   }
   d->restart_interval = desc->slice_parameter.restart_interval;

   /* 从整段 JPEG 里找 ECS（SOS 之后）的位置：跳过 SOI/APPn/DQT/SOF/DHT，
    * 遇到 SOS(0xDA) 时按段长跳过段头即为熵编码数据起点。 */
   p = (const uint8_t *)decoder->bs_ptr - decoder->bs_size;
   end = p + decoder->bs_size;
   while (p + 4 <= end) {
      if (p[0] != 0xff) { p++; continue; }
      uint8_t m = p[1];
      if (m == 0xd8 || m == 0x01 || (m >= 0xd0 && m <= 0xd7)) { p += 2; continue; }
      if (m == 0xda) {
         n = ((uint32_t)p[2] << 8) | p[3];
         d->ecs_offset = (uint32_t)(p - ((const uint8_t *)decoder->bs_ptr - decoder->bs_size)) + 2 + n;
         break;
      }
      n = ((uint32_t)p[2] << 8) | p[3];
      p += 2 + n;
   }

   if (getenv("MWV207_JPEGDUMP"))
      fprintf(stderr, "[JPG] bs=%u ecs=%u %ux%u comp=%u ri=%u hs=%u/%u/%u\n",
              decoder->bs_size, d->ecs_offset, d->width, d->height,
              d->num_components, d->restart_interval,
              d->comp[0].hs, d->comp[1].hs, d->comp[2].hs);
}

static struct mwv207_jpeg_state *
jpeg_get_state(struct mwv207_video_decoder *decoder, uint32_t width, uint32_t height)
{
   struct mwv207_video_dec *dec = decoder->decoder;
   struct mwv207_jpeg_state *st = dec->jpeg_state;

   if (st && st->width == width && st->height == height)
      return st;
   mwv207_dec_jpeg_destroy_state(dec);

   st = calloc(1, sizeof(*st));
   if (!st)
      return NULL;
   st->width = width;
   st->height = height;
   dec->jpeg_state = st;
   return st;
}

void
mwv207_dec_jpeg_destroy_state(struct mwv207_video_dec *dec)
{
   struct mwv207_jpeg_state *st = dec->jpeg_state;

   if (!st)
      return;
   if (st->aux)
      mwv207_video_buffer_destroy((struct pipe_video_buffer *)st->aux);
   if (st->stream)
      mwv207_video_buffer_destroy((struct pipe_video_buffer *)st->stream);
   if (st->out)
      mwv207_video_buffer_destroy((struct pipe_video_buffer *)st->out);
   free(st);
   dec->jpeg_state = NULL;
}

static void
jpeg_build_aux(struct mwv207_jpeg_desc *d, uint8_t *aux)
{
   uint32_t i, t;
   const uint8_t *ac1 = d->ac_val[0], *ac2 = d->ac_val[1];
   const uint8_t *dc1 = d->dc_val[0], *dc2 = d->dc_val[1];

   memset(aux, 0, JPEG_AUX_SIZE);
   for (t = 0; t < 3; t++) {
      uint32_t src = MIN2(d->comp[t].qs, 3u);
      if (t == 0) src = 0;
      for (i = 0; i < 64; i++)
         aux[t * 64 + jpeg_zigzag[i]] = d->qtab[src][i];
   }
   /* 硬件要求 AC1/DC1 装 luma：按 Ta[0]/Td[0] 交换 */
   if (d->ac_sel[0] == 1) { const uint8_t *tmp = ac1; ac1 = ac2; ac2 = tmp; }
   if (d->dc_sel[0] == 1) { const uint8_t *tmp = dc1; dc1 = dc2; dc2 = tmp; }
   memcpy(aux + 192,          ac1, JPEG_AC_SIZE);
   memcpy(aux + 192 + 162,    ac2, JPEG_AC_SIZE);
   memcpy(aux + 192 + 324,    dc1, JPEG_DC_SIZE);
   memcpy(aux + 192 + 336,    dc2, JPEG_DC_SIZE);

   if (debug_get_bool_option("MWV207_JPEG_AUXSWAB", true)) {
      uint32_t *w = (uint32_t *)aux;
      for (i = 0; i < JPEG_AUX_SIZE / 4; i++)
         w[i] = __builtin_bswap32(w[i]);
   }
}

static void
jpeg_write_vlc_lengths(struct mwv207_video_reg_buf *reg_buf, struct mwv207_jpeg_desc *d)
{
   static const uint32_t ac_r0[6] = {
      JMDEC_AC1_CODE1_CNT, JMDEC_AC1_CODE2_CNT, JMDEC_AC1_CODE3_CNT,
      JMDEC_AC1_CODE4_CNT, JMDEC_AC1_CODE5_CNT, JMDEC_AC1_CODE6_CNT };
   static const uint32_t ac_r1[4] = {
      JMDEC_AC1_CODE7_CNT, JMDEC_AC1_CODE8_CNT, JMDEC_AC1_CODE9_CNT,
      JMDEC_AC1_CODE10_CNT };
   static const uint32_t ac_r2[4] = {
      JMDEC_AC1_CODE11_CNT, JMDEC_AC1_CODE12_CNT, JMDEC_AC1_CODE13_CNT,
      JMDEC_AC1_CODE14_CNT };
   static const uint32_t ac_r3[6] = {
      JMDEC_AC1_CODE15_CNT, JMDEC_AC1_CODE16_CNT,
      JMDEC_AC2_CODE1_CNT, JMDEC_AC2_CODE2_CNT, JMDEC_AC2_CODE3_CNT,
      JMDEC_AC2_CODE4_CNT };
   static const uint32_t ac_r4[4] = {
      JMDEC_AC2_CODE5_CNT, JMDEC_AC2_CODE6_CNT, JMDEC_AC2_CODE7_CNT,
      JMDEC_AC2_CODE8_CNT };
   static const uint32_t ac_r5[4] = {
      JMDEC_AC2_CODE9_CNT, JMDEC_AC2_CODE10_CNT, JMDEC_AC2_CODE11_CNT,
      JMDEC_AC2_CODE12_CNT };
   static const uint32_t ac_r6[4] = {
      JMDEC_AC2_CODE13_CNT, JMDEC_AC2_CODE14_CNT, JMDEC_AC2_CODE15_CNT,
      JMDEC_AC2_CODE16_CNT };
   static const uint32_t dc_r0[8] = {
      JMDEC_DC1_CODE1_CNT, JMDEC_DC1_CODE2_CNT, JMDEC_DC1_CODE3_CNT,
      JMDEC_DC1_CODE4_CNT, JMDEC_DC1_CODE5_CNT, JMDEC_DC1_CODE6_CNT,
      JMDEC_DC1_CODE7_CNT, JMDEC_DC1_CODE8_CNT };
   static const uint32_t dc_r1[8] = {
      JMDEC_DC1_CODE9_CNT, JMDEC_DC1_CODE10_CNT, JMDEC_DC1_CODE11_CNT,
      JMDEC_DC1_CODE12_CNT, JMDEC_DC1_CODE13_CNT, JMDEC_DC1_CODE14_CNT,
      JMDEC_DC1_CODE15_CNT, JMDEC_DC1_CODE16_CNT };
   static const uint32_t dc_r2[8] = {
      JMDEC_DC2_CODE1_CNT, JMDEC_DC2_CODE2_CNT, JMDEC_DC2_CODE3_CNT,
      JMDEC_DC2_CODE4_CNT, JMDEC_DC2_CODE5_CNT, JMDEC_DC2_CODE6_CNT,
      JMDEC_DC2_CODE7_CNT, JMDEC_DC2_CODE8_CNT };
   static const uint32_t dc_r3[8] = {
      JMDEC_DC2_CODE9_CNT, JMDEC_DC2_CODE10_CNT, JMDEC_DC2_CODE11_CNT,
      JMDEC_DC2_CODE12_CNT, JMDEC_DC2_CODE13_CNT, JMDEC_DC2_CODE14_CNT,
      JMDEC_DC2_CODE15_CNT, JMDEC_DC2_CODE16_CNT };
   const uint8_t *ac1 = d->ac_cnt[0], *ac2 = d->ac_cnt[1];
   const uint8_t *dc1 = d->dc_cnt[0], *dc2 = d->dc_cnt[1];
   uint32_t i;

   if (d->ac_sel[0] == 1) { const uint8_t *t = ac1; ac1 = ac2; ac2 = t; }
   if (d->dc_sel[0] == 1) { const uint8_t *t = dc1; dc1 = dc2; dc2 = t; }

   for (i = 0; i < 6; i++) reg_buf->set_reg(reg_buf, ac_r0[i], ac1[i]);
   for (i = 0; i < 4; i++) reg_buf->set_reg(reg_buf, ac_r1[i], ac1[6 + i]);
   for (i = 0; i < 4; i++) reg_buf->set_reg(reg_buf, ac_r2[i], ac1[10 + i]);
   for (i = 0; i < 2; i++) reg_buf->set_reg(reg_buf, ac_r3[i], ac1[14 + i]);
   for (i = 0; i < 4; i++) reg_buf->set_reg(reg_buf, ac_r3[2 + i], ac2[i]);
   for (i = 0; i < 4; i++) reg_buf->set_reg(reg_buf, ac_r4[i], ac2[4 + i]);
   for (i = 0; i < 4; i++) reg_buf->set_reg(reg_buf, ac_r5[i], ac2[8 + i]);
   for (i = 0; i < 4; i++) reg_buf->set_reg(reg_buf, ac_r6[i], ac2[12 + i]);

   for (i = 0; i < 8; i++) reg_buf->set_reg(reg_buf, dc_r0[i], dc1[i]);
   for (i = 0; i < 8; i++) reg_buf->set_reg(reg_buf, dc_r1[i], dc1[8 + i]);
   for (i = 0; i < 8; i++) reg_buf->set_reg(reg_buf, dc_r2[i], dc2[i]);
   for (i = 0; i < 8; i++) reg_buf->set_reg(reg_buf, dc_r3[i], dc2[8 + i]);
}

static void
jpeg_set_addr(struct mwv207_video_reg_buf *reg_buf, uint32_t id_lsb,
              struct mwv207_bo *bo, uint64_t offset)
{
   uint32_t id_msb;

   switch (id_lsb) {
   case JMDEC_STREAM_BASE_LSB:      id_msb = JMDEC_STREAM_BASE_MSB; break;
   case JMDEC_QTABLE_BASE_LSB:      id_msb = JMDEC_QTABLE_BASE_MSB; break;
   case JMDEC_DEC_OUT_YBASE_LSB:    id_msb = JMDEC_DEC_OUT_YBASE_MSB; break;
   case JMDEC_DEC_OUT_CBASE_LSB:    id_msb = JMDEC_DEC_OUT_CBASE_MSB; break;
   case JMDEC_JPG_CH_OUT_BASE_LSB:  id_msb = JMDEC_JPG_CH_OUT_BASE_MSB; break;
   case JMDEC_PP_OUT_LU_BASE_U_LSB: id_msb = JMDEC_PP_OUT_LU_BASE_U_MSB; break;
   case JMDEC_PP_OUT_CH_BASE_U_LSB: id_msb = JMDEC_PP_OUT_CH_BASE_U_MSB; break;
   default: return;
   }
   reg_buf->set_addr_reg_hi(reg_buf, id_msb, bo, offset, MWV207_BO_ACC_FLAG_WRITE);
   reg_buf->set_addr_reg(reg_buf, id_lsb, bo, offset, MWV207_BO_ACC_FLAG_WRITE);
}

/* ---------------------------------------------------------------------------
 * FIX(jm9100-oss): 码流补零 —— 让宽度不是 128 像素粒度的 JPEG 真正走硬解。
 *
 * MWV207 的 JPEG 核按 PIC_MB_WIDTH=（128 像素为单位）的列数扫码流，也就是
 * 每行 ceil(w/128)*8 个 MCU；而 JPEG 码流里只有 ceil(w/16) 列。缺的列在
 * **每行末尾**，硬件于是把下一行的数据当成上一行剩下的 MCU 吃掉 —— 表现
 * 就是“第一行正确、之后整体斜移”（实测 320/448/160 全是这种形态）。
 *
 * 对策：把熵编码段（ECS）逐 MCU 解出来重新发一遍，在每行最后一个真 MCU
 * 之后补若干个“全零 MCU”（每个块 DC 差分 0 + AC EOB）。补出来的列落在
 * 图像右侧，由 PPU 的 OUT_WIDTH 裁掉。
 *
 * 配套前提（缺一不可）：目标面的 stride 必须 >= ceil(w/128)*128，否则补出来
 * 的行会越过行尾。见 mwv207_video_buffer.c 的 128 对齐（MWV207_VIDEO_BUF_ALIGN128）。
 *
 * 关闭开关：MWV207_JPEG_NOPAD=1。
 * ------------------------------------------------------------------------- */

struct jpeg_bits_in {
   const uint8_t *p, *end;
   uint32_t acc;
   int nacc;
   bool err;
};

struct jpeg_bits_out {
   uint8_t *buf;
   size_t cap, len;
   uint32_t acc;
   int nacc;
   bool err;
};

struct jpeg_vlc {
   int32_t mincode[17];
   int32_t maxcode[18];
   int32_t valptr[17];
   const uint8_t *vals;
   /* JPEG_HUFF_LUT_BITS 位快表：lut_len[idx] != 0 表示“接下来的码字长度”，
    * lut_sym 是符号。只收录长度 <= JPEG_HUFF_LUT_BITS 的码字。 */
   uint8_t lut_len[1u << JPEG_HUFF_LUT_BITS];
   uint8_t lut_sym[1u << JPEG_HUFF_LUT_BITS];
};

struct jpeg_vlc_enc {
   bool have[256];
   uint8_t len[256];
   uint16_t code[256];
};

static void
jpeg_bits_in_fill(struct jpeg_bits_in *b)
{
   while (b->nacc <= 24 && b->p < b->end) {
      uint8_t v = *b->p;
      /* 熵编码段里的 0xFF00 是转义，还原成 0xFF；其它 0xFFxx 是标记（RSTn/EOI），
       * 停在这里不再吃字节，由调用方决定跳过还是收尾。 */
      if (v == 0xff) {
         if (b->p + 1 >= b->end)
            break;
         if (b->p[1] != 0x00)
            break;
         b->p += 2;
      } else {
         b->p++;
      }
      b->acc = (b->acc << 8) | v;
      b->nacc += 8;
   }
}

static int
jpeg_bits_in_get(struct jpeg_bits_in *b)
{
   if (b->nacc == 0) {
      jpeg_bits_in_fill(b);
      if (b->nacc == 0) {
         b->err = true;
         return 0;
      }
   }
   b->nacc--;
   return (int)((b->acc >> b->nacc) & 1u);
}

/* 一次取 n 位（原来的逐位实现是补零里最热的一段）。acc 的低 nacc 位就是
 * 接下来要读的比特，所以直接移位一次到位。 */
static uint32_t
jpeg_bits_in_getn(struct jpeg_bits_in *b, int n)
{
   if (n <= 0)
      return 0;
   while (b->nacc < n && b->p < b->end) {
      int before = b->nacc;

      jpeg_bits_in_fill(b);
      if (b->nacc == before)      /* 撞到标记/流尾，fill 没有进展 */
         break;
   }
   if (b->nacc < n) {
      /* 位不够（码流被标记截断）：把剩余位吐出来并把流标记成错误 */
      uint32_t v = b->nacc > 0 ? (b->acc & ((1u << b->nacc) - 1u)) : 0u;

      v <<= (n - b->nacc);
      b->nacc = 0;
      b->err = true;
      return v;
   }
   b->nacc -= n;
   return (b->acc >> b->nacc) & ((n >= 32) ? 0xffffffffu : ((1u << n) - 1u));
}

static void
jpeg_bits_out_byte(struct jpeg_bits_out *b, uint8_t v)
{
   if (b->len + 2 > b->cap) {
      b->err = true;
      return;
   }
   b->buf[b->len++] = v;
   if (v == 0xff)
      b->buf[b->len++] = 0x00;
}

static void
jpeg_bits_out_put(struct jpeg_bits_out *b, uint32_t v, int n)
{
   if (n <= 0)
      return;
   b->acc = (b->acc << n) | (v & ((n >= 32) ? 0xffffffffu : ((1u << n) - 1u)));
   b->nacc += n;
   while (b->nacc >= 8) {
      b->nacc -= 8;
      jpeg_bits_out_byte(b, (uint8_t)((b->acc >> b->nacc) & 0xffu));
   }
}

/* 收尾：用 1 补到字节边界（JPEG 允许的填充） */
static void
jpeg_bits_out_flush(struct jpeg_bits_out *b)
{
   if (b->nacc > 0) {
      int n = 8 - b->nacc;
      jpeg_bits_out_put(b, (1u << n) - 1u, n);
   }
}

static void
jpeg_vlc_build_dec(struct jpeg_vlc *t, const uint8_t *cnt, const uint8_t *vals)
{
   int32_t code = 0;
   uint32_t i, k = 0;

   t->vals = vals;
   for (i = 1; i <= 16; i++) {
      t->valptr[i] = (int32_t)k;
      t->mincode[i] = code;
      code += cnt[i - 1];
      k += cnt[i - 1];
      t->maxcode[i] = cnt[i - 1] ? code - 1 : -1;
      code <<= 1;
   }
   t->maxcode[17] = 0x7fffffff;

   /* 建快表：长度 l <= JPEG_HUFF_LUT_BITS 的码字 c 覆盖
    * [c << (BITS-l), (c+1) << (BITS-l)) 这一段索引。 */
   memset(t->lut_len, 0, sizeof(t->lut_len));
   for (int l = 1; l <= JPEG_HUFF_LUT_BITS; l++) {
      int sh = JPEG_HUFF_LUT_BITS - l;

      for (int32_t c = t->mincode[l]; t->maxcode[l] >= 0 && c <= t->maxcode[l]; c++) {
         int32_t idx = t->valptr[l] + (c - t->mincode[l]);

         if (idx < 0 || idx >= 256)
            continue;
         int32_t base = c << sh;
         for (int32_t j = 0; j < (1 << sh); j++) {
            if (base + j >= (int32_t)ARRAY_SIZE(t->lut_len))
               break;
            t->lut_len[base + j] = (uint8_t)l;
            t->lut_sym[base + j] = t->vals[idx];
         }
      }
   }
}

static void
jpeg_vlc_build_enc(struct jpeg_vlc_enc *e, const uint8_t *cnt, const uint8_t *vals)
{
   int32_t code = 0;
   uint32_t k = 0;

   memset(e, 0, sizeof(*e));
   for (int l = 1; l <= 16; l++) {
      for (int i = 0; i < cnt[l - 1]; i++) {
         uint8_t sym = vals[k++];
         e->have[sym] = true;
         e->len[sym] = (uint8_t)l;
         e->code[sym] = (uint32_t)code;
         code++;
      }
      code <<= 1;
   }
}

static int
jpeg_huff_decode(struct jpeg_bits_in *b, const struct jpeg_vlc *t)
{
   int32_t code = 0;

   /* 快路径：够 JPEG_HUFF_LUT_BITS 位就查表（常见码字一下就命中）。 */
   if (b->nacc < JPEG_HUFF_LUT_BITS)
      jpeg_bits_in_fill(b);
   if (b->nacc >= JPEG_HUFF_LUT_BITS) {
      uint32_t idx = (b->acc >> (b->nacc - JPEG_HUFF_LUT_BITS)) &
                     ((1u << JPEG_HUFF_LUT_BITS) - 1u);
      uint8_t l = t->lut_len[idx];

      if (l) {
         b->nacc -= l;
         return t->lut_sym[idx];
      }
   }

   for (int l = 1; l <= 16; l++) {
      code = (code << 1) | jpeg_bits_in_get(b);
      if (b->err)
         return -1;
      if (code <= t->maxcode[l]) {
         int32_t idx = t->valptr[l] + (code - t->mincode[l]);
         if (idx < 0 || idx >= 256)
            return -1;
         return t->vals[idx];
      }
   }
   return -1;
}

/* 解一个块（DC + AC）并按同一套表原样重发；失败表示码流/表不对劲 */
static bool
jpeg_reemit_block(struct jpeg_bits_in *in, struct jpeg_bits_out *out,
                  const struct jpeg_vlc *dc, const struct jpeg_vlc_enc *dce,
                  const struct jpeg_vlc *ac, const struct jpeg_vlc_enc *ace)
{
   int s = jpeg_huff_decode(in, dc);
   int k;

   if (s < 0 || !dce->have[s])
      return false;
   jpeg_bits_out_put(out, dce->code[s], dce->len[s]);
   if (s)
      jpeg_bits_out_put(out, jpeg_bits_in_getn(in, s), s);
   if (in->err || out->err)
      return false;

   k = 1;
   while (k < 64) {
      int r = jpeg_huff_decode(in, ac);
      int run, size;

      if (r < 0 || !ace->have[r])
         return false;
      run = r >> 4;
      size = r & 15;
      jpeg_bits_out_put(out, ace->code[r], ace->len[r]);
      if (size == 0) {
         if (run == 15) {         /* ZRL */
            k += 16;
            continue;
         }
         break;                   /* EOB */
      }
      k += run;
      if (k > 63)
         return false;
      jpeg_bits_out_put(out, jpeg_bits_in_getn(in, size), size);
      if (in->err || out->err)
         return false;
      k += 1;
   }
   return !in->err && !out->err;
}

/* 把 ECS 重排成“每行 MCU 数 = ceil(w/128)*8”的码流。成功返回 malloc 的缓冲
 * （调用方负责 free）并写 *out_len；不需要或失败返回 NULL。 */
static uint8_t *
jpeg_pad_ecs(struct mwv207_jpeg_desc *d, const uint8_t *ecs, uint32_t ecs_len,
             uint32_t *out_len, bool restart_stripped)
{
   struct jpeg_bits_in in = { .p = ecs, .end = ecs + ecs_len };
   struct jpeg_bits_out out = { 0 };
   struct jpeg_vlc dcl[4], acl[4];
   struct jpeg_vlc_enc dce[4], ace[4];
   uint32_t w = d->width, h = d->height;
   uint32_t hmax = 1, vmax = 1, mcux, mcuy, cols_h, pad, per_col, i;
   uint32_t zero_bits = 0;

   /* 带重启间隔（DRI）的码流这里不做：RSTn 标记按字节对齐，补零会让它错位，
    * 需要另写一套“按重启段补”的逻辑。这种图交给上层拒绝、回落软解。 */
   if (d->num_components < 1 || d->num_components > 3 ||
       (d->restart_interval != 0 && !restart_stripped))
      return NULL;
   for (i = 0; i < d->num_components; i++) {
      if (d->comp[i].hs < 1 || d->comp[i].vs < 1 ||
          d->comp[i].hs > 4 || d->comp[i].vs > 4)
         return NULL;
      if (d->comp[i].hs > hmax) hmax = d->comp[i].hs;
      if (d->comp[i].vs > vmax) vmax = d->comp[i].vs;
   }
   /* 硬件的一个“列组”是 128 个亮度像素 = 128/(8*hmax) 个 MCU 列。 */
   if (128 % (8 * hmax) != 0)
      return NULL;
   per_col = 128 / (8 * hmax);
   mcux = (w + 8 * hmax - 1) / (8 * hmax);
   mcuy = (h + 8 * vmax - 1) / (8 * vmax);
   cols_h = ((w + 127) / 128) * per_col;
   if (cols_h <= mcux)
      return NULL;
   pad = cols_h - mcux;

   for (i = 0; i < d->num_components; i++) {
      uint32_t ds = MIN2(d->dc_sel[i], 1u), as = MIN2(d->ac_sel[i], 1u);
      if (!d->hload[ds] || !d->hload[as])
         return NULL;
      jpeg_vlc_build_dec(&dcl[i], d->dc_cnt[ds], d->dc_val[ds]);
      jpeg_vlc_build_dec(&acl[i], d->ac_cnt[as], d->ac_val[as]);
      jpeg_vlc_build_enc(&dce[i], d->dc_cnt[ds], d->dc_val[ds]);
      jpeg_vlc_build_enc(&ace[i], d->ac_cnt[as], d->ac_val[as]);
   }

   /* 一个全零 MCU 的位数：每个块 DC 类别 0 + EOB */
   for (i = 0; i < d->num_components; i++) {
      int blocks = d->comp[i].hs * d->comp[i].vs;

      if (!dce[i].have[0] || !ace[i].have[0x00])
         return NULL;
      zero_bits += (uint32_t)blocks * (dce[i].len[0] + ace[i].len[0x00]);
   }

   /* 上界：ECS 原长 + 每行补的零 MCU + 余量 */
   out.cap = (size_t)ecs_len + (size_t)mcuy * pad * (zero_bits + 7) / 8 + 64;
   out.buf = malloc(out.cap);
   if (!out.buf)
      return NULL;

   for (uint32_t y = 0; y < mcuy; y++) {
      for (uint32_t x = 0; x < mcux; x++) {
         /* MCU 内块顺序：按分量顺序，每分量 hs*vs 块 */
         for (i = 0; i < d->num_components && !in.err; i++) {
            int blocks = d->comp[i].hs * d->comp[i].vs;

            for (int b = 0; b < blocks; b++) {
               if (!jpeg_reemit_block(&in, &out, &dcl[i], &dce[i],
                                      &acl[i], &ace[i]))
                  goto fail;
            }
         }
      }
      /* 行尾补零 MCU */
      for (uint32_t p = 0; p < pad; p++) {
         for (i = 0; i < d->num_components; i++) {
            int blocks = d->comp[i].hs * d->comp[i].vs;

            for (int b = 0; b < blocks; b++) {
               jpeg_bits_out_put(&out, dce[i].code[0], dce[i].len[0]);
               jpeg_bits_out_put(&out, ace[i].code[0x00], ace[i].len[0x00]);
            }
         }
      }
   }
   jpeg_bits_out_flush(&out);
   /* 末尾补 EOI（FF D9）。一定要补：ECS 后面接的是驱动 memset 出来的零，
    * 而“全零比特”在 Huffman 里是合法码字（DC 类别 0 + EOB），解码器会把
    * 这些填充零当成无穷多个黑块继续解下去，最后几块会落回本行尾部，把
    * 最后一行右侧几个真实 MCU 覆盖成黑色（448 的 24..27、720 的 44 号 MCU
    * 就是这么黑的，MAE 只有 1.x 所以一开始没发现，靠逐 16x16 单元统计才暴露）。
    * 补上 EOI 后解码器在第一个标记处停下，实测 448 尾部差异归零。
    * 这个标记不做 00 转义：它本身就是 marker，靠 out.buf 直写。 */
   if (!out.err && out.len + 2 <= out.cap) {
      out.buf[out.len++] = 0xff;
      out.buf[out.len++] = 0xd9;
   }
   if (out.err) {
      free(out.buf);
      return NULL;
   }
   *out_len = (uint32_t)out.len;
   return out.buf;
fail:
   free(out.buf);
   return NULL;
}

/* 补零 + 缓存（docs §11.43.6）。
 *
 * 补零是 CPU 侧重编码（整帧 Huffman 解一遍再按新列数重新序列化，1366×768
 * 每帧约 4 ms）。而最常见的使用场景恰好是“同一张图反复提交”——看图、
 * 幻灯片、ffmpeg -loop 1 压测都是同一个 ECS 一遍遍送来。所以按
 * (CRC32, 长度, 宽高) 记一份上一次的结果，命中就直接拿来用。
 *
 * CRC32 一次扫描约 1 GB/s（75 KB 的 1366×768 不到 0.1 ms），比重新补零便宜
 * 一两个数量级；真实视频流每帧内容都不同，只会多出这一次扫描的开销。
 *
 * 返回值：命中时返回内部缓存（*owned = false，调用者不能 free）；
 * 未命中时返回新分配的缓冲（*owned = true）。失败返回 NULL。
 */
static uint8_t *
jpeg_pad_ecs_cached(struct mwv207_video_decoder *decoder,
                    struct mwv207_jpeg_desc *d, const uint8_t *ecs,
                    uint32_t ecs_len, uint32_t *out_len, bool *owned,
                    bool *hit, bool restart_stripped)
{
   bool use_cache = !debug_get_bool_option("MWV207_JPEG_NOPADCACHE", false);
   uint32_t crc = 0;

   *owned = true;
   *hit = false;
   if (use_cache) {
      crc = util_hash_crc32(ecs, ecs_len);
      if (decoder->jpeg_pad_cache &&
          decoder->jpeg_pad_cache_crc == crc &&
          decoder->jpeg_pad_cache_src_len == ecs_len &&
          decoder->jpeg_pad_cache_w == d->width &&
          decoder->jpeg_pad_cache_h == d->height) {
         *out_len = decoder->jpeg_pad_cache_len;
         *owned = false;
         *hit = true;
         return decoder->jpeg_pad_cache;
      }
   }

   uint8_t *buf = jpeg_pad_ecs(d, ecs, ecs_len, out_len, restart_stripped);
   if (!buf)
      return NULL;

   if (use_cache) {
      void *n = realloc(decoder->jpeg_pad_cache, *out_len);
      if (n) {
         decoder->jpeg_pad_cache = n;
         memcpy(n, buf, *out_len);
         decoder->jpeg_pad_cache_len = *out_len;
         decoder->jpeg_pad_cache_crc = crc;
         decoder->jpeg_pad_cache_src_len = ecs_len;
         decoder->jpeg_pad_cache_w = d->width;
         decoder->jpeg_pad_cache_h = d->height;
      } else {
         /* 缓存分配失败不影响正确性，下次重新补零即可 */
         free(decoder->jpeg_pad_cache);
         decoder->jpeg_pad_cache = NULL;
      }
   }
   return buf;
}

/* 厂商实测的 JPEG 寄存器序列（tools/vendor-capture/vendor-jpeg-regs.txt，
 * 在 jmgpu KMD 的 dec_write_reg 上用 kprobe 抓的 1920x1080 单帧）。
 * 与 H.264/VP9 的差别：
 *   - DEC_OUT_DIS=1：解码器不往 0x104/0x10c 的 Y/C 面写，输出经内部通路进 PPU；
 *   - PIC_MB_WIDTH 用 (width+127)/128 的单位（1920 -> 15），高度 (height+15)/16；
 *   - PPU 输入按 960x540 配置并用 PP0_DUP_HOR/VER=1 做 2x2 复制，
 *     输出直接落到应用 surface 的 Y/C 面（PP_OUT_LU/CH_BASE）。
 */
static void
jpeg_program_vendor(struct mwv207_video_decoder *decoder,
                    struct pipe_video_buffer *target,
                    struct mwv207_jpeg_state *st, uint32_t ecs_len,
                    uint32_t jmode, uint32_t mb_w, uint32_t mb_h,
                    bool restart_stripped)
{
   struct mwv207_video_dec *dec = decoder->decoder;
   struct mwv207_video_reg_buf *reg_buf = dec->reg_buf;
   struct mwv207_jpeg_desc *d = &decoder->picture_desc.jpeg;
   struct mwv207_video_buffer *out = (struct mwv207_video_buffer *)target;
   struct mwv207_resource *y_res = NULL, *c_res = NULL;
   struct pipe_resource *pres = NULL;
   uint32_t w = d->width, h = d->height;
   uint32_t mb_w_v = (w + 127) / 128, mb_h_v = (h + 15) / 16;

   (void)mb_w; (void)mb_h;

   if (out->resources[0]) {
      y_res = (struct mwv207_resource *)out->resources[0];
      pres = out->resources[0];
   }
   if (out->num_planes > 1 && out->resources[1])
      c_res = (struct mwv207_resource *)out->resources[1];

   /* FIX(jm9100-oss): 必须和 H.264/HEVC/VP9 一样先铺 common config。
    * 其中 JMDEC_DEC_CLK_GATE_E = DEC_X170_INTERNAL_CLOCK_GATING(=1) 是
    * 解码器内部时钟门控的开关；JPEG 原来漏了这一步，reset 留下的
    * CLK_GATE_E = 0 一直生效，DEC_E 一拉高就报 STRM_CORRUPTED。 */
   mwv207_dec_set_common_config_regs(dec);
   reg_buf->set_reg(reg_buf, JMDEC_DEC_MODE, 3);
   reg_buf->set_reg(reg_buf, JMDEC_FILTERING_DIS, 1);
   reg_buf->set_reg(reg_buf, JMDEC_DEC_OUT_DIS, 1);
   {
      const char *e = getenv("MWV207_JPEG_MBW");
      reg_buf->set_reg(reg_buf, JMDEC_PIC_MB_WIDTH, e ? (uint32_t)atoi(e) : mb_w_v);
   }
   /* 与厂商 502 条逐位对齐：厂商的 word 0x010 = 0x07802200 =
    * PIC_MB_WIDTH(15)<<23 | PIC_HEIGHT_IN_CBS(136)<<6，也就是
    * **PIC_MB_HEIGHT_P 写 0**、高度只放在 HEIGHT_IN_CBS（= mb_h*2，8 像素行）。
    * 我们原来把 mb_h 写进 PIC_MB_HEIGHT_P 让 word 变成 0x07822000，
    * 多出 bit17，JPEG 核直接报 STRM_CORRUPTED。 */
   reg_buf->set_reg(reg_buf, JMDEC_PIC_MB_HEIGHT_P, 0);
   reg_buf->set_reg(reg_buf, JMDEC_PIC_HEIGHT_IN_CBS, mb_h_v * 2);
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_MODE, jmode);
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_STREAM_ALL, 1);
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_QTABLES, d->num_components);
   /* 厂商不置 HUFFMAN_E（AC/DC 码长走 0x40..0x68 寄存器） */
   reg_buf->set_reg(reg_buf, JMDEC_STRM_START_BIT, 0);
   reg_buf->set_reg(reg_buf, JMDEC_STREAM_LEN, ecs_len);
   reg_buf->set_reg(reg_buf, JMDEC_STRM_BUFFER_LEN, ecs_len);
   reg_buf->set_reg(reg_buf, JMDEC_START_CODE_E, 0);
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_SLICE_H, 0);
   /* 高度是 16 的倍数时（64x64、320x240）写 0 会让硬件报 STRM_CORRUPTED
    * 并 TDR；1080(1080%16=8)、4K(2250%16=10) 写 1 正常。统一写 1。 */
   reg_buf->set_reg(reg_buf, JMDEC_PJPEG_FILDOWN_E, 1);
   reg_buf->set_reg(reg_buf, JMDEC_PJPEG_SS, 0);
   reg_buf->set_reg(reg_buf, JMDEC_PJPEG_SE, 63);
   reg_buf->set_reg(reg_buf, JMDEC_APF_THRESHOLD, 8);
   reg_buf->set_reg(reg_buf, JMDEC_DEC_BUSWIDTH, 2);
   reg_buf->set_reg(reg_buf, JMDEC_DEC_MAX_BURST, 16);
   reg_buf->set_reg(reg_buf, JMDEC_AXI_RD_OSTD_THRESHOLD, 64);
   reg_buf->set_reg(reg_buf, JMDEC_AXI_WR_OSTD_THRESHOLD, 64);
   reg_buf->set_reg(reg_buf, JMDEC_TIMEOUT_OVERRIDE_E, 1);
   reg_buf->set_reg(reg_buf, JMDEC_TIMEOUT_CYCLES, 0x500000);
   reg_buf->set_reg(reg_buf, JMDEC_EXT_TIMEOUT_OVERRIDE_E, 1);
   reg_buf->set_reg(reg_buf, JMDEC_EXT_TIMEOUT_CYCLES, 0x500000);
   if (d->dc_sel[1] == 1) reg_buf->set_reg(reg_buf, JMDEC_CB_DC_VLCTABLE, 1);
   if (d->ac_sel[1] == 1) reg_buf->set_reg(reg_buf, JMDEC_CB_AC_VLCTABLE, 1);
   if (d->dc_sel[2] == 1) reg_buf->set_reg(reg_buf, JMDEC_CR_DC_VLCTABLE, 1);
   if (d->ac_sel[2] == 1) reg_buf->set_reg(reg_buf, JMDEC_CR_AC_VLCTABLE, 1);

   jpeg_set_addr(reg_buf, JMDEC_STREAM_BASE_LSB, st->stream->res->bo, 0);
   jpeg_set_addr(reg_buf, JMDEC_QTABLE_BASE_LSB, st->aux->res->bo, 0);

   /* PPU 1:1 直通。厂商抓包里的 "960x540 输入 + 2x2 复制" 只适用于
    * 它那次抓的特定流；按全分辨率解码时 DUP_HOR/DUP_VER 会把每个像素
    * 复制成 2x2，输出 PSNR 只有 ~28 dB、86.7% 相邻像素完全相同。
    * MWV207_JPEG_PPDUP=1 可退回厂商的 2x2 复制路径做对比。 */
   int ppdup = debug_get_bool_option("MWV207_JPEG_PPDUP", false);
   reg_buf->set_reg(reg_buf, JMDEC_PP_OUT_E_U, 1);
   /* 输出面是 NV12，stride 必须是 surface 的实际行宽（64 对齐），
    * 不能直接用图像宽度：t320(320x240) 用 320 会把 Y 写溢出到 UV 区，
    * 表现为 Y 全 0、UV 有数据。 */
   uint32_t out_y_stride = pres ? mwv207_resource(pres)->level_infos[0].stride : w;
   if (!out_y_stride) out_y_stride = w;
   reg_buf->set_reg(reg_buf, JMDEC_PP_OUT_Y_STRIDE, out_y_stride);
   reg_buf->set_reg(reg_buf, JMDEC_PP_OUT_C_STRIDE, out_y_stride);
   /* FIX(jm9100-oss): 解码器内部按 ceil(w/128)*128 行进（PIC_MB_WIDTH 的
    * 单位是 128 像素），PPU 若按 w 取输入行宽，行推进就和解码器不一致：
    * 第一行对、之后整体斜移。MWV207_JPEG_PPINPAD 可现场 A/B：
    *   未设/0 -> 老行为（IN_WIDTH = w）
    *   1       -> IN_WIDTH = ceil(w/128)*128
    *   N       -> IN_WIDTH = N（手工试别的值） */
   uint32_t in_w = ppdup ? w / 2 : w;
   if (getenv("MWV207_JPEG_PPINPAD")) {
      int v = atoi(getenv("MWV207_JPEG_PPINPAD"));
      uint32_t pad = (w + 127) / 128 * 128;
      if (ppdup) pad /= 2;
      in_w = v > 1 ? (uint32_t)v : (v ? pad : in_w);
   }
   reg_buf->set_reg(reg_buf, JMDEC_PP_IN_WIDTH_U, in_w);
   /* FIX(jm9100-oss): 解码器内部输出的行推进量。默认由 IN_WIDTH 推导，宽度
    * 不是 128 对齐时会和解码器实际写的 MCU 列数（ceil(w/128)*8 列）不一致，
    * 表现为第一行对、之后整体斜移。MWV207_JPEG_PPSTRIDE 直接指定 Y 行跨度，
    * C 跨度默认取其一半（可用 MWV207_JPEG_PPSTRIDE_C 覆盖）。 */
   {
      const char *ps = getenv("MWV207_JPEG_PPSTRIDE");
      if (ps) {
         uint32_t ys = atoi(ps);
         const char *pc = getenv("MWV207_JPEG_PPSTRIDE_C");
         uint32_t cs = pc ? (uint32_t)atoi(pc) : ys / 2;
         reg_buf->set_reg(reg_buf, JMDEC_PP_IN_Y_STRIDE, ys);
         reg_buf->set_reg(reg_buf, JMDEC_PP_IN_C_STRIDE, cs);
         fprintf(stderr, "[JPG] pp_in_stride Y=%u C=%u\n", ys, cs);
      }
   }
   reg_buf->set_reg(reg_buf, JMDEC_PP_IN_HEIGHT_U, ppdup ? h / 2 : h);
   reg_buf->set_reg(reg_buf, JMDEC_PP_OUT_WIDTH_U, w);
   reg_buf->set_reg(reg_buf, JMDEC_PP_OUT_HEIGHT_U, h);
   reg_buf->set_reg(reg_buf, JMDEC_PP0_DUP_HOR_U, ppdup ? 1 : 0);
   reg_buf->set_reg(reg_buf, JMDEC_PP0_DUP_VER_U, ppdup ? 1 : 0);
   reg_buf->set_reg(reg_buf, JMDEC_PP0_SCALE1_OUT_WIDTH_U, w);
   reg_buf->set_reg(reg_buf, JMDEC_PP0_SCALE1_OUT_HEIGHT_U, h);
   if (y_res)
      jpeg_set_addr(reg_buf, JMDEC_PP_OUT_LU_BASE_U_LSB, y_res->bo, 0);
   if (c_res)
      jpeg_set_addr(reg_buf, JMDEC_PP_OUT_CH_BASE_U_LSB, c_res->bo, 0);
   else if (y_res)
      jpeg_set_addr(reg_buf, JMDEC_PP_OUT_CH_BASE_U_LSB, y_res->bo,
                    (uint64_t)w * h);
   (void)mb_w_v; (void)pres;

   /* 厂商窗口（tools/vendor-capture/vendor-jpeg-window.txt）里 word 0x008 =
    * 0x00003400，也就是 DEC_CLK_GATE_E(4b@12) = 3、TILED_MODE_LSB(bit10) = 1；
    * 我们 common config 写的是 CLK_GATE_E = 1、TILED_MODE 不设。JPEG 与
    * H.264 的窗口在这里不同，先把它变成可现场 A/B 的开关。 */
   reg_buf->set_reg(reg_buf, JMDEC_DEC_CLK_GATE_E,
                    getenv("MWV207_JPEG_CLKGATE") ?
                       atoi(getenv("MWV207_JPEG_CLKGATE")) : 3);
   reg_buf->set_reg(reg_buf, JMDEC_TILED_MODE_LSB,
                    getenv("MWV207_JPEG_TILED") ?
                       atoi(getenv("MWV207_JPEG_TILED")) : 1);
   reg_buf->set_reg(reg_buf, JMDEC_TILED_MODE_MSB, 0);
   reg_buf->set_reg(reg_buf, JMDEC_DRM_E,
                    getenv("MWV207_JPEG_DRM") ?
                       atoi(getenv("MWV207_JPEG_DRM")) : 0);

   reg_buf->set_reg(reg_buf, JMDEC_DEC_E, 1);
   if (getenv("MWV207_JPEGREGS")) {
      reg_buf->dump_regs(reg_buf);
      for (uint32_t wi = 0; wi < reg_buf->size / 4; wi++)
         fprintf(stderr, "JRAW 0x%03x %08x\n", wi * 4, reg_buf->regbuf[wi]);
   }
}

/* ---- 带重启间隔（DRI）的码流：先重编码成一段连续扫描（§11.44） ----
 *
 * 硬件（厂商路径）遇到 RSTn 标记就停下，只解出第一个重启段，画面其余部分是黑的。
 * 所以把 RSTn 去掉：DC 差分在每一段开头是相对 0 编的，去掉标记后必须重新按
 * “连续差分”写一遍；AC 系数与量化无关，原样重发即可。去完后就是普通单段扫描，
 * 补零逻辑（jpeg_pad_ecs）可以照常跑。 */

/* JPEG 的附加位还原：n 位无符号值 v 里，小于 2^(n-1) 的是负数 */
static int32_t
jpeg_extend(int32_t v, uint32_t n)
{
   if (n == 0)
      return 0;
   if (v < (int32_t)(1u << (n - 1)))
      return v - (int32_t)((1u << n) - 1u);
   return v;
}

/* DC 差分要发几位（等于 |v| 的比特长度，0 用 0 位 = 类别 0） */
static uint32_t
jpeg_dc_category(int32_t v)
{
   uint32_t a = v < 0 ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
   uint32_t n = 0;

   while (a) {
      n++;
      a >>= 1;
   }
   return n;
}

/* 丢弃不足一字节的余位（RSTn 之前码流会被 1 填充到字节边界） */
static void
jpeg_bits_in_align_byte(struct jpeg_bits_in *b)
{
   b->nacc -= b->nacc % 8;
}

static bool
jpeg_bits_in_read_marker(struct jpeg_bits_in *b, uint8_t *marker)
{
   if (b->p + 2 > b->end || b->p[0] != 0xff)
      return false;
   *marker = b->p[1];
   b->p += 2;
   return true;
}

/* 把带 RSTn 的 ECS 重发成单段扫描（无重启标记），成功返回 malloc 缓冲 */
static uint8_t *
jpeg_strip_restart(struct mwv207_jpeg_desc *d, const uint8_t *ecs,
                   uint32_t ecs_len, uint32_t *out_len)
{
   struct jpeg_bits_in in = { .p = ecs, .end = ecs + ecs_len };
   struct jpeg_bits_out out = { 0 };
   struct jpeg_vlc dcl[4], acl[4];
   struct jpeg_vlc_enc dce[4], ace[4];
   int32_t src_pred[4] = { 0 }, out_pred[4] = { 0 };
   uint32_t hmax = 1, vmax = 1, mcux, mcuy, blocks = 0, i;
   const uint32_t ri = d->restart_interval;

   if (d->num_components < 1 || d->num_components > 3 || ri == 0)
      return NULL;
   for (i = 0; i < d->num_components; i++) {
      if (d->comp[i].hs < 1 || d->comp[i].vs < 1 ||
          d->comp[i].hs > 4 || d->comp[i].vs > 4)
         return NULL;
      if (d->comp[i].hs > hmax)
         hmax = d->comp[i].hs;
      if (d->comp[i].vs > vmax)
         vmax = d->comp[i].vs;
      blocks += d->comp[i].hs * d->comp[i].vs;
   }
   if (128 % (8 * hmax) != 0)
      return NULL;
   mcux = (d->width + 8 * hmax - 1) / (8 * hmax);
   mcuy = (d->height + 8 * vmax - 1) / (8 * vmax);
   if (mcux == 0 || mcuy == 0)
      return NULL;

   for (i = 0; i < d->num_components; i++) {
      uint32_t ds = MIN2(d->dc_sel[i], 1u), as = MIN2(d->ac_sel[i], 1u);

      if (!d->hload[ds] || !d->hload[as])
         return NULL;
      jpeg_vlc_build_dec(&dcl[i], d->dc_cnt[ds], d->dc_val[ds]);
      jpeg_vlc_build_dec(&acl[i], d->ac_cnt[as], d->ac_val[as]);
      jpeg_vlc_build_enc(&dce[i], d->dc_cnt[ds], d->dc_val[ds]);
      jpeg_vlc_build_enc(&ace[i], d->ac_cnt[as], d->ac_val[as]);
   }

   /* 上界：DC 类别变长最多每块多 2 字节，再加上尾部 EOI 与余量 */
   out.cap = (size_t)ecs_len + (size_t)mcux * mcuy * blocks * 2 + 64;
   out.buf = malloc(out.cap);
   if (!out.buf)
      return NULL;

   uint32_t total = mcux * mcuy;

   for (uint32_t m = 0; m < total; m++) {
      if (m && (m % ri) == 0) {
         /* 重启边界：源流的 DC 预测器归零，并把 RSTn 吃掉 */
         uint8_t marker;

         jpeg_bits_in_align_byte(&in);
         if (!jpeg_bits_in_read_marker(&in, &marker) ||
             marker < 0xd0 || marker > 0xd7)
            goto fail;
         for (i = 0; i < d->num_components; i++)
            src_pred[i] = 0;
      }
      for (uint32_t c = 0; c < d->num_components; c++) {
         for (uint32_t blk = 0; blk < d->comp[c].hs * d->comp[c].vs; blk++) {
            int s = jpeg_huff_decode(&in, &dcl[c]);
            int32_t delta, abs_dc, out_delta;
            uint32_t cat, bits;

            if (s < 0 || s > 16)
               goto fail;
            abs_dc = src_pred[c];
            if (s) {
               uint32_t v = jpeg_bits_in_getn(&in, s);

               if (in.err)
                  goto fail;
               delta = jpeg_extend((int32_t)v, (uint32_t)s);
            } else {
               delta = 0;
            }
            abs_dc = src_pred[c] = src_pred[c] + delta;
            out_delta = abs_dc - out_pred[c];
            out_pred[c] = abs_dc;
            cat = jpeg_dc_category(out_delta);
            if (cat > 16 || !dce[c].have[cat])
               goto fail;
            jpeg_bits_out_put(&out, dce[c].code[cat], dce[c].len[cat]);
            if (cat) {
               bits = out_delta < 0 ?
                  (uint32_t)(out_delta + (int32_t)((1u << cat) - 1u)) :
                  (uint32_t)out_delta;
               jpeg_bits_out_put(&out, bits, (int)cat);
            }

            int k = 1;

            while (k < 64) {
               int r = jpeg_huff_decode(&in, &acl[c]);
               int run, size;

               if (r < 0 || !ace[c].have[r])
                  goto fail;
               run = r >> 4;
               size = r & 15;
               jpeg_bits_out_put(&out, ace[c].code[r], ace[c].len[r]);
               if (size == 0) {
                  if (run == 15) {
                     k += 16;
                     continue;
                  }
                  break;
               }
               k += run;
               if (k > 63)
                  goto fail;
               jpeg_bits_out_put(&out, jpeg_bits_in_getn(&in, size), size);
               if (in.err || out.err)
                  goto fail;
               k += 1;
            }
         }
      }
      if (in.err || out.err)
         goto fail;
   }

   jpeg_bits_out_flush(&out);
   /* 和补零一样要以 EOI 收尾，否则流缓冲的零字节会被当成合法码字继续解 */
   if (out.len + 2 > out.cap)
      goto fail;
   out.buf[out.len++] = 0xff;
   out.buf[out.len++] = 0xd9;
   *out_len = (uint32_t)out.len;
   return out.buf;

fail:
   free(out.buf);
   return NULL;
}

void
mwv207_dec_jpeg_set_regs(struct mwv207_video_decoder *decoder,
                         struct pipe_video_buffer *target)
{
   struct mwv207_video_dec *dec = decoder->decoder;
   struct mwv207_video_reg_buf *reg_buf = dec->reg_buf;
   struct mwv207_jpeg_desc *d = &decoder->picture_desc.jpeg;
   struct mwv207_video_buffer *bs_buf = decoder->bs_buffers[decoder->cur_buffer];
   struct mwv207_video_buffer *out_buf = (struct mwv207_video_buffer *)target;
   struct mwv207_jpeg_state *st;
   const uint8_t *base = (const uint8_t *)decoder->bs_ptr - decoder->bs_size;
   uint32_t width = d->width, height = d->height;
   uint32_t ecs_len, out_w_y, luma_size, frame_bytes, mb_w, mb_h;
   unsigned dec_mode = 3;
   int env;

   if (!width || !height || !bs_buf || !d->ecs_offset ||
       d->ecs_offset >= decoder->bs_size) {
      reg_buf->set_reg(reg_buf, JMDEC_DEC_E, 0);
      decoder->frame_skipped = true;
      return;
   }

   st = jpeg_get_state(decoder, width, height);
   if (!st) {
      reg_buf->set_reg(reg_buf, JMDEC_DEC_E, 0);
      decoder->frame_skipped = true;
      return;
   }

   /* 解码输出面：平铺 NV12（几何同 vp9），由 PPU 转到 target */
   out_w_y = align(4u * align(width, 8) * 8u, 64u * 8u) / 8u;
   luma_size = out_w_y * 2u * ((height + 6u) / 8u);
   frame_bytes = luma_size + (out_w_y / 2u) * ((height + 6u) / 8u);
   if (!st->out || st->out_size < frame_bytes) {
      st->out = mwv207_video_buffer_create_2(decoder->base.context,
                                             frame_bytes, PIPE_USAGE_STAGING);
      st->out_size = frame_bytes;
   }

   /* 默认只把 ECS 放到独立缓冲（起点位 0）。MWV207_JPEG_WHOLE=1 则整段 JPEG
    * 原样上传，并按 ST 的 256B 页/32 位交换公式算 STRM_START_BIT。 */
   bool whole = debug_get_bool_option("MWV207_JPEG_WHOLE", false);
   uint32_t strm_start_bit = 0;
   if (whole) {
      ecs_len = decoder->bs_size;
      uint32_t e = d->ecs_offset;
      uint32_t page = e >> 8, word = (e & 0xff) >> 2, bit = (e & 3) * 8;
      if (page & 1) word += 64;
      if (word & 1) bit += 32;
      strm_start_bit = ((word * 32u + bit) & 0x7fu);
   } else {
      ecs_len = decoder->bs_size - d->ecs_offset;
   }

   /* FIX(jm9100-oss): 宽度不是 128 像素粒度时，把 ECS 重排成硬件期望的
    * ceil(w/128)*8 列（每行末尾补全零 MCU）。前提是输出面的 Y stride 已经
    * 覆盖补出来的宽度，否则多出来的列会写越行尾到下一行 —— 这时宁可不补，
    * 让上层（VA 前端）拒绝掉这个尺寸、回落软件解码。 */
   uint8_t *scan_buf = NULL;      /* 去重启后的扫描（本函数 free） */
   uint8_t *pad_buf = NULL;       /* 补零结果（可能来自缓存，不一定 free） */
   uint32_t pad_len = 0;
   bool pad_owned = false;
   bool restart_stripped = false;
   const uint8_t *ecs_src = whole ? base : (base + d->ecs_offset);

   if (!whole && d->restart_interval &&
       !debug_get_bool_option("MWV207_JPEG_NOSTRIP", false)) {
      /* 硬件遇到 RSTn 就停下（只解出第一个重启段，其余全黑），先把重启标记
       * 去掉、DC 差分改成整段连续，再交给后面的补零逻辑（§11.44）。 */
      uint32_t strip_len = 0;

      scan_buf = jpeg_strip_restart(d, ecs_src, ecs_len, &strip_len);
      if (!scan_buf) {
         debug_printf("mwv207: JPEG %ux%u 带重启间隔且无法重编码，丢帧\n",
                      width, height);
         reg_buf->set_reg(reg_buf, JMDEC_DEC_E, 0);
         decoder->frame_skipped = true;
         return;
      }
      ecs_src = scan_buf;
      ecs_len = strip_len;
      restart_stripped = true;
   }

   if (!whole) {
      uint32_t hmax = 1, per_col = 8, mcux, cols_h, cols_px, out_y_stride;
      unsigned i;

      for (i = 0; i < d->num_components; i++)
         if (d->comp[i].hs > hmax)
            hmax = d->comp[i].hs;
      if (128 % (8 * hmax) == 0)
         per_col = 128 / (8 * hmax);
      mcux = (width + 8 * hmax - 1) / (8 * hmax);
      cols_h = ((width + 127) / 128) * per_col;
      cols_px = ((width + 127) / 128) * 128;
      /* 目标面的真实行宽（与 jpeg_program_vendor 里 PP_OUT_Y_STRIDE 同源） */
      out_y_stride = out_buf->resources[0] ?
         mwv207_resource(out_buf->resources[0])->level_infos[0].stride : 0;

      if (cols_h > mcux) {
         /* 非 128 对齐宽度：必须补零，否则硬件会按 ceil(w/128)*8 列去扫，
          * 第一行之后整体错行（可能还触发 STRM_CORRUPTED + TDR）。 */
         if (!debug_get_bool_option("MWV207_JPEG_NOPAD", false) &&
             out_y_stride >= cols_px) {
            bool hit = false;
            pad_buf = jpeg_pad_ecs_cached(decoder, d, ecs_src, ecs_len,
                                          &pad_len, &pad_owned, &hit,
                                          restart_stripped);
            if (pad_buf) {
               ecs_src = pad_buf;
               ecs_len = pad_len;
            }
         }
         if (!pad_buf) {
            /* 补不了（带重启间隔/图文四/灰度等，或输出面 stride 不够）：
             * 干净地丢帧，让上层看到解码错误，而不是解出一张错位图。 */
            debug_printf("mwv207: JPEG %ux%u 需要补零 MCU 但不受支持"
                         "（stride %u 需 >= %u），丢帧\n",
                         width, height, out_y_stride, cols_px);
            free(scan_buf);
            reg_buf->set_reg(reg_buf, JMDEC_DEC_E, 0);
            decoder->frame_skipped = true;
            return;
         }
      }
   }
   /* MWV207_JPEG_VRAM=1：厂商把 stream/qtable 放在板上显存（低地址 0x0ce23000/
    * 0x00d24000），先用 VRAM 放置排除"JPEG 的 AXI 只读显存"这个可能。 */
   unsigned stream_usage = debug_get_bool_option("MWV207_JPEG_VRAM", false) ?
      PIPE_USAGE_DEFAULT : PIPE_USAGE_STAGING;
   /* FIX(jm9100-oss): 硬件按 ceil(w/128)*128 解码，宽度对齐余量 slack>=16 时
    * 多出的 MCU 列会越过 ECS 末尾继续读流缓冲。缓冲若紧贴 ECS 结尾，读到的是
    * 未定义数据 -> STRM_CORRUPTED(bit1) + 2s TDR（实测 320/368/448/645 全错，
    * 而 slack<=14 的 256/376/500/512 正常）。给流缓冲尾部留 8KB 零填充，
    * 让越界 MCU 读到 0 字节（Huffman 里的合法 EOB），解码得以正常收尾。
    * 另外对齐到 4096 而不是紧贴，避免不同尺寸间复用缓冲时残留上一帧数据。 */
   uint32_t stream_need = align(ecs_len + JPEG_STREAM_PAD, 4096);
   if (!st->stream || st->stream_size < stream_need) {
      st->stream = mwv207_video_buffer_create_2(decoder->base.context,
                                                stream_need, stream_usage);
      st->stream_size = stream_need;
   }
   memcpy(st->stream->virtual_addr, ecs_src, ecs_len);
   free(scan_buf);
   scan_buf = NULL;
   if (pad_owned)
      free(pad_buf);
   pad_buf = NULL;
   memset((char *)st->stream->virtual_addr + ecs_len, 0,
          st->stream_size - ecs_len);
   __builtin___clear_cache((char *)st->stream->virtual_addr,
                           (char *)st->stream->virtual_addr + st->stream_size);

   if (!st->aux)
      st->aux = mwv207_video_buffer_create_2(decoder->base.context,
                                             JPEG_AUX_SIZE, stream_usage);
   jpeg_build_aux(d, st->aux->virtual_addr);
   if (getenv("MWV207_JPEG_AUXDUMP")) {
      FILE *sf = fopen("/tmp/jstream.bin", "wb");
      if (sf) { fwrite(st->stream->virtual_addr, 1, ecs_len, sf); fclose(sf); }
      FILE *af = fopen("/tmp/jaux.bin", "wb");
      if (af) { fwrite(st->aux->virtual_addr, 1, JPEG_AUX_SIZE, af); fclose(af); }
   }
   __builtin___clear_cache((char *)st->aux->virtual_addr,
                           (char *)st->aux->virtual_addr + JPEG_AUX_SIZE);
   jpeg_write_vlc_lengths(reg_buf, d);

   if (!st->out) {
      reg_buf->set_reg(reg_buf, JMDEC_DEC_E, 0);
      decoder->frame_skipped = true;
      return;
   }

   mb_w = ALIGN(width, 16) / 16;
   mb_h = ALIGN(height, 16) / 16;

   /* 厂商实测路径（tools/vendor-capture/vendor-jpeg-regs.txt）：JPEG 不走
    * DEC_OUT_* 内存面（DEC_OUT_DIS=1），由内部通路进 PPU，PPU 按半尺寸输入
    * + 2x2 复制直接写到应用 surface。MWV207_JPEG_VENDOR=0 可退回旧路径。 */
   if (debug_get_bool_option("MWV207_JPEG_VENDOR", true)) {
      uint32_t jmode_v = (d->comp[0].hs == 2 && d->comp[0].vs == 2) ? 2 : 3;
      /* 厂商的 502 条写里没有 0x8(TAB_SWAP)/0x0a(STRM_SWAP)，也就是沿用
       * 硬件默认值；我们的 common config 对"非 HEVC/VP9"会写
       * TAB_SWAP=3、STRM_SWAP=7，反而把表与码流打乱。这里按厂商口径
       * 显式写回 0（环境变量仍可覆盖，便于继续对比）。 */
      /* TAB_SWAP=3 与厂商窗口实测值一致（0x008 = 0x00003400 的
       * bit12..15）。写 0 会让硬件不做表字节交换，量化表被当成大端
       * 读入 -> 解码结果整体偏暗、PSNR 只有 ~28 dB。 */
      reg_buf->set_reg(reg_buf, JMDEC_DEC_TAB_SWAP, 3);
      reg_buf->set_reg(reg_buf, JMDEC_DEC_STRM_SWAP, 0);
      if (getenv("MWV207_JPEG_TABSWAP"))
         reg_buf->set_reg(reg_buf, JMDEC_DEC_TAB_SWAP, atoi(getenv("MWV207_JPEG_TABSWAP")));
      if (getenv("MWV207_JPEG_STRMSWAP"))
         reg_buf->set_reg(reg_buf, JMDEC_DEC_STRM_SWAP, atoi(getenv("MWV207_JPEG_STRMSWAP")));
      jpeg_program_vendor(decoder, target, st, ecs_len, jmode_v, mb_w, mb_h,
                          restart_stripped);
      return;
   }

   env = getenv("MWV207_JPEG_DECMODE") ? atoi(getenv("MWV207_JPEG_DECMODE")) : 3;
   dec_mode = env;

   /* PPU：tiled NV12 -> target（套路照抄 vp9_program_pp） */
   {
      mwv207_pp_unit_config ppu_ext_cfg[DEC_MAX_PPU_COUNT] = {0};
      uint32_t in_width = align(width, 16), in_height = align(height, 16);

      dec->dec_param.bit_depth = 8;
      dec->dec_param.w_align = 6;
      dec->dec_param.pp_enabled = 1;
      dec->dec_param.use_video_compressor = 0;
      mwv207_video_dec_get_hw_features_by_id(0x00001F76, &dec->hw_feature);
      mwv207_dec_pp_params_init(dec, ppu_ext_cfg, 8, target);
      mwv207_pp_unit_set_int_config(dec->ppu_cfg, ppu_ext_cfg, 8, 0, 0);
      if (mwv207_check_pp_unit_config(&dec->hw_feature, in_width, in_height,
                                      0, dec->ppu_cfg))
         MWV207_LOG(MWV207_LEVEL_ERROR, "jpeg: pp config check failed\n");
      mwv207_calc_each_pp_buffer_size(dec->ppu_cfg, 0, 0);
      mwv207_pp_set_regs(reg_buf, &dec->hw_feature, &dec->ppu_cfg[0], 0, 0);
      reg_buf->set_reg(reg_buf, JMDEC_PP_IN_FORMAT_U, 1);
   }

   reg_buf->set_reg(reg_buf, JMDEC_DEC_MODE, dec_mode);
   reg_buf->set_reg(reg_buf, JMDEC_FILTERING_DIS, 1);
   reg_buf->set_reg(reg_buf, JMDEC_PIC_MB_WIDTH, mb_w);
   reg_buf->set_reg(reg_buf, JMDEC_PIC_MB_HEIGHT_P, mb_h);
   /* JPEG_MODE: 4:2:0 -> 2, 4:2:2 -> 3（按 luma 的采样因子判定） */
   uint32_t jmode = (d->comp[0].hs == 2 && d->comp[0].vs == 2) ? 3 : 2;
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_MODE, jmode);
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_STREAM_ALL,
                    debug_get_bool_option("MWV207_JPEG_STREAMALL", true) ? 1 : 0);
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_QTABLES, d->num_components);
   reg_buf->set_reg(reg_buf, JMDEC_HUFFMAN_E, 1);
   reg_buf->set_reg(reg_buf, JMDEC_STRM_START_BIT, strm_start_bit);
   reg_buf->set_reg(reg_buf, JMDEC_STREAM_LEN, ecs_len);
   reg_buf->set_reg(reg_buf, JMDEC_STRM_BUFFER_LEN, st->stream_size);
   reg_buf->set_reg(reg_buf, JMDEC_JPEG_SLICE_H, 0);
   reg_buf->set_reg(reg_buf, JMDEC_START_CODE_E,
                    debug_get_bool_option("MWV207_JPEG_STARTCODE", false) ? 1 : 0);
   if (d->dc_sel[1] == 1) reg_buf->set_reg(reg_buf, JMDEC_CB_DC_VLCTABLE, 1);
   if (d->ac_sel[1] == 1) reg_buf->set_reg(reg_buf, JMDEC_CB_AC_VLCTABLE, 1);
   if (d->dc_sel[2] == 1) reg_buf->set_reg(reg_buf, JMDEC_CR_DC_VLCTABLE, 1);
   if (d->ac_sel[2] == 1) reg_buf->set_reg(reg_buf, JMDEC_CR_AC_VLCTABLE, 1);
   if (d->restart_interval && !restart_stripped) {
      reg_buf->set_reg(reg_buf, JMDEC_SYNC_MARKER_E, 1);
      reg_buf->set_reg(reg_buf, JMDEC_PJPEG_REST_FREQ, d->restart_interval);
   }
   if ((height & 15) != 0)
      reg_buf->set_reg(reg_buf, JMDEC_PJPEG_FILDOWN_E, 1);

   if (debug_get_bool_option("MWV207_JPEG_PJPEG", false)) {
      reg_buf->set_reg(reg_buf, JMDEC_PJPEG_E, 1);
      reg_buf->set_reg(reg_buf, JMDEC_PJPEG_LAST_SCAN_E, 1);
      reg_buf->set_reg(reg_buf, JMDEC_JPEG_INTERLEAVED_E, 1);
   }
   if ((env = getenv("MWV207_JPEG_TABSWAP") ? atoi(getenv("MWV207_JPEG_TABSWAP")) : -1) >= 0)
      reg_buf->set_reg(reg_buf, JMDEC_DEC_TAB_SWAP, env);
   if ((env = getenv("MWV207_JPEG_STRMSWAP") ? atoi(getenv("MWV207_JPEG_STRMSWAP")) : -1) >= 0)
      reg_buf->set_reg(reg_buf, JMDEC_DEC_STRM_SWAP, env);

   jpeg_set_addr(reg_buf, JMDEC_STREAM_BASE_LSB, st->stream->res->bo, 0);
   jpeg_set_addr(reg_buf, JMDEC_QTABLE_BASE_LSB, st->aux->res->bo, 0);
   jpeg_set_addr(reg_buf, JMDEC_DEC_OUT_YBASE_LSB, st->out->res->bo, 0);
   jpeg_set_addr(reg_buf, JMDEC_JPG_CH_OUT_BASE_LSB, st->out->res->bo, luma_size);
   jpeg_set_addr(reg_buf, JMDEC_DEC_OUT_CBASE_LSB, st->out->res->bo, luma_size);
   reg_buf->set_reg(reg_buf, JMDEC_DEC_OUT_Y_STRIDE, out_w_y);
   reg_buf->set_reg(reg_buf, JMDEC_DEC_OUT_C_STRIDE, out_w_y);
   (void)out_buf;

   reg_buf->set_reg(reg_buf, JMDEC_DEC_E, 1);

   if (getenv("MWV207_JPEGDUMP"))
      fprintf(stderr, "[JPG] mode=%u mb=%ux%u jmode=%u len=%u out_w=%u luma=%u\n",
              dec_mode, mb_w, mb_h, jmode, ecs_len, out_w_y, luma_size);
}
