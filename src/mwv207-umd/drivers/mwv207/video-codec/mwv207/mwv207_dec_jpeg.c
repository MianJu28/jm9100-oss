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
#include "util/macros.h"
#include "util/u_debug.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 流缓冲尾部零填充：吸收 128 对齐导致的越界 MCU 读 */
#define JPEG_STREAM_PAD (8u * 1024u)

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
                    uint32_t jmode, uint32_t mb_w, uint32_t mb_h)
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
   reg_buf->set_reg(reg_buf, JMDEC_PP_IN_WIDTH_U, ppdup ? w / 2 : w);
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
   memcpy(st->stream->virtual_addr, base + (whole ? 0 : d->ecs_offset), ecs_len);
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
      jpeg_program_vendor(decoder, target, st, ecs_len, jmode_v, mb_w, mb_h);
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
   if (d->restart_interval) {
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
