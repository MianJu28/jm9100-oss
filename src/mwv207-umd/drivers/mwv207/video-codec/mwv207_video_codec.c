/*
* Copyright (c) 2020 ChangSha JingJiaMicro Electronics Co., Ltd.
* All rights reserved.
*
* Author:
*      shanjinkui <shanjinkui@jingjiamicro.com>
*
* Permission is hereby granted, free of charge, to any person obtaining a
* copy of this software and associated documentation files (the "Software"),
* to deal in the Software without restriction, including without limitation
* the rights to use, copy, modify, merge, publish, distribute, sublicense,
* and/or sell copies of the Software, and to permit persons to whom the
* Software is furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice (including the next
* paragraph) shall be included in all copies or substantial portions of the
* Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
* ChangSha JingJiaMicro Electronics Co., Ltd. AND/OR ITS SUPPLIERS BE LIABLE
* FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
* OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

#include "mwv207_video_codec.h"
#include "mwv207_log.h"
#include "mwv207_video_decoder.h"
#include "vl/vl_decoder.h"
#include "vl/vl_video_buffer.h"

static bool
mwv207_profile_supported(struct pipe_screen *screen,
                        enum pipe_video_profile profile,
                        enum pipe_video_entrypoint entrypoint)
{
   assert(screen);
   /* FIX(jm9100-oss): 原表还声明过 PIPE_VIDEO_PROFILE_MPEG4_AVC_HIGH422 /
    * HIGH444，现已收回（I-3）。依据：
    *  1) 解码器寄存器表（mwv207_video_dec_8170table.h 共 1840 项）里没有
    *     "色度采样格式" 选择字段，仅有 word7 bit30 的 JMDEC_BLACKWHITE_E
    *     用于 chroma_format_idc==0（单色）；原厂闭源 VAAPI 驱动的寄存器
    *     文档串亦写作 "chroma format idc. 0=4:0:0. 1=4:2:0"。
    *  2) 原厂闭源驱动 jmgpu_QueryConfigProfiles 自己声明的 H.264 profile
    *     只有 ConstrainedBaseline/Main/High（+ 条件性 Multiview/StereoHigh），
    *     没有 4:2:2 / 4:4:4。
    *  3) libva 1.22 的 VAProfile 枚举里根本没有 H264 High422/High444，
    *     VAAPI 客户端无法表达该请求。
    * 该硬件的 H.264 硬解只有 4:0:0 与 4:2:0 两种采样；本驱动此前把
    * chroma_format_idc 硬置为 1、视频缓冲模板硬编码 420，声明 422/444
    * 只会让客户端（如 ffmpeg 按 pix_fmt 直接要 VA_RT_FORMAT_YUV422）建出
    * 无法下载/解码正确的配置。收回声明后客户端会正确回退到软件解码。
    *
    * 同理收回 PIPE_VIDEO_PROFILE_MPEG4_AVC_HIGH10（I-4）：原厂特性表对
    * hw_build_id 0x1F76 确实写了 h264_high10_support=1，但本驱动直接按
    * bit_depth=10 提交时 **解码作业会挂死 DEC 管线**（实测一个 10 帧
    * High10 样片触发 6 次 `job from 'av:h264:df0' to 'mwv207_dec0',
    * timed out!`，irq state reg 0x00010102，靠 TDR 回收），输出面全 0。
    * Hantro 系的 10bit H.264 需要 high10p 位流预转换，本驱动没有实现；
    * 原厂闭源驱动自己也不声明 High10。收回声明后 ffmpeg 会回退软件解码，
    * 不会再把 DEC 管线拖进超时循环。 */
   switch (profile) {
   case PIPE_VIDEO_PROFILE_MPEG4_AVC_BASELINE:
   case PIPE_VIDEO_PROFILE_MPEG4_AVC_CONSTRAINED_BASELINE:
   case PIPE_VIDEO_PROFILE_MPEG4_AVC_MAIN:
   case PIPE_VIDEO_PROFILE_MPEG4_AVC_EXTENDED:
   case PIPE_VIDEO_PROFILE_MPEG4_AVC_HIGH:
   case PIPE_VIDEO_PROFILE_HEVC_MAIN:
   case PIPE_VIDEO_PROFILE_HEVC_MAIN_10:
   case PIPE_VIDEO_PROFILE_VP9_PROFILE0:
      return entrypoint != PIPE_VIDEO_ENTRYPOINT_ENCODE;
   case PIPE_VIDEO_PROFILE_JPEG_BASELINE:
      /* JPEG baseline 走 DEC_MODE=3 + JPEG_MODE=2 的独立通路。硬件特性表
       * 声明 jpeg_support=1（progressive=0），寄存器窗口已与厂商逐字对齐，
       * 缺的是 common config 里的 CLK_GATE_E（见 mwv207_dec_jpeg.c）。 */
      return entrypoint == PIPE_VIDEO_ENTRYPOINT_BITSTREAM;
   case PIPE_VIDEO_PROFILE_VP9_PROFILE2:
      /* A5：Profile 2（10bit 4:2:0）2026-11-10 实测通过（64x64 ~ 1080p 多帧、
       * 含 inter 帧，与软件解码逐位一致、零 TDR），默认声明。仍拒绝
       * Profile 1/3（4:2:2 / 4:4:4）—— 硬件没有采样格式选择字段。 */
      return mwv207_vp9_10bit_enabled() &&
             entrypoint != PIPE_VIDEO_ENTRYPOINT_ENCODE;
   default:
      return false;
   }
}

static int
mwv207_get_video_param(struct pipe_screen *pscreen,
                      enum pipe_video_profile profile,
                      enum pipe_video_entrypoint entrypoint,
                      enum pipe_video_cap param)
{
   switch (param) {
   case PIPE_VIDEO_CAP_SUPPORTED:
      return mwv207_profile_supported(pscreen, profile, entrypoint);
   case PIPE_VIDEO_CAP_NPOT_TEXTURES:
      return 1;
   case PIPE_VIDEO_CAP_MAX_WIDTH:
   case PIPE_VIDEO_CAP_MAX_HEIGHT:
      return vl_video_buffer_max_size(pscreen);
   case PIPE_VIDEO_CAP_PREFERED_FORMAT:
      
      return PIPE_FORMAT_NV12;
   case PIPE_VIDEO_CAP_PREFERS_INTERLACED:
      return false;
   case PIPE_VIDEO_CAP_SUPPORTS_INTERLACED:
      return false;
   case PIPE_VIDEO_CAP_SUPPORTS_PROGRESSIVE:
      return true;
   case PIPE_VIDEO_CAP_MAX_LEVEL:
      return vl_level_supported(pscreen, profile);
   default:
      return 0;
   }
}

static bool
mwv207_is_video_format_supported(struct pipe_screen *pscreen,
                                enum pipe_format format,
                                enum pipe_video_profile profile,
                                enum pipe_video_entrypoint entrypoint)
{
   
   
   bool ret = false;
   switch (format) {
   case PIPE_FORMAT_NV12:
      ret = true;
      break;
   case PIPE_FORMAT_P010:
   case PIPE_FORMAT_P016:
      /* FIX(jm9100-oss): 10bit 视频面由 R16_UNORM / R16G16_UNORM 两个平面
       * 组成(vl_video_buffer 的 P010/P016 模板)。只有在这两个采样格式
       * 真的出现在 texture_infos 表里时才接受 10bit，避免再次“广播了
       * VA_RT_FORMAT_YUV420_10BPP 却建不出平面”的谎报。 */
      ret = pscreen->is_format_supported(pscreen, PIPE_FORMAT_R16_UNORM,
                                         PIPE_TEXTURE_2D, 0, 0,
                                         PIPE_BIND_SAMPLER_VIEW) &&
            pscreen->is_format_supported(pscreen, PIPE_FORMAT_R16G16_UNORM,
                                         PIPE_TEXTURE_2D, 0, 0,
                                         PIPE_BIND_SAMPLER_VIEW);
      break;
   default:
      break;
   }

   /* FIX(jm9100-oss): 原实现是两个独立 switch, 第二个按 profile 的 switch
    * 无条件 ret = true, 把第一个按 format 的判定结果整体覆盖(OR 语义)。
    * 后果: P010/P016/YV12/IYUV/UYVY/YUYV/BGRA 等一律被谎报支持——
    * VA 前端 config.c 据此广播 VA_RT_FORMAT_YUV420_10BPP, ffmpeg/mpv
    * 为 10bit 流创建 P010 surface, 而纹理格式表(texture_infos)并无
    * R16_UNORM/R16G16_UNORM, P010 平面建不出 sampler view, 渲染端
    * blit 全拒 → 10bit HEVC 硬解黑屏(mwv207_blit.c:947)。
    * 正确语义是 AND: format 支持 && 该 profile 的解码链路可用。
    * 例外: VPP 配置传入 PIPE_VIDEO_PROFILE_UNKNOWN, 不做 profile 过滤。
    * I-3: 这里不再列 MPEG4_AVC_HIGH422/HIGH444 —— 硬件只有 4:0:0/4:2:0，
    * 声明了只会让 ffmpeg 按 pix_fmt 直接要 VA_RT_FORMAT_YUV422 并建出
    * 无法正确解码的配置（详见 mwv207_profile_supported 上方注释）。
    * I-4: 同样不列 MPEG4_AVC_HIGH10 —— 10bit H.264 提交会挂死 DEC 管线
    * （见上方注释），声明只会把 ffmpeg 拖进 TDR 超时循环。 */
   if (ret && profile != PIPE_VIDEO_PROFILE_UNKNOWN) {
      switch (profile) {
      case PIPE_VIDEO_PROFILE_MPEG4_AVC_BASELINE:
      case PIPE_VIDEO_PROFILE_MPEG4_AVC_CONSTRAINED_BASELINE:
      case PIPE_VIDEO_PROFILE_MPEG4_AVC_MAIN:
      case PIPE_VIDEO_PROFILE_MPEG4_AVC_EXTENDED:
      case PIPE_VIDEO_PROFILE_MPEG4_AVC_HIGH:
      case PIPE_VIDEO_PROFILE_HEVC_MAIN:
      case PIPE_VIDEO_PROFILE_HEVC_MAIN_10:
      case PIPE_VIDEO_PROFILE_VP9_PROFILE0:
      case PIPE_VIDEO_PROFILE_JPEG_BASELINE:
         /* JPEG baseline 输出 NV12（硬件 JPEG_MODE=2 直接产 4:2:0）。 */
         break;
      case PIPE_VIDEO_PROFILE_VP9_PROFILE2:
         /* A5：P010 面 + Profile 2。MWV207_VP9_10BIT_DISABLE 可整体关掉。 */
         if (!mwv207_vp9_10bit_enabled())
            ret = false;
         break;
      default:
         ret = false;
         break;
      }
   }
   return ret;
}

void
mwv207_context_video_codec_init(struct pipe_context *context)
{
   mwv207_log_init();
   MWV207_LOG(MWV207_LEVEL_INFO, "\n");
   context->screen->get_video_param = mwv207_get_video_param;
   context->screen->is_video_format_supported =
      mwv207_is_video_format_supported;
   context->create_video_codec = mwv207_create_codec;
   context->create_video_buffer = mwv207_pipe_video_buffer_create;
}

struct pipe_video_codec *
mwv207_create_codec(struct pipe_context *context,
                   const struct pipe_video_codec *codec)
{
   return mwv207_create_decoder(context, codec);
}

