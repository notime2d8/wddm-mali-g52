/*
 * codecs.cpp - vdectest for HEVC Main and Main 10, VP9 profile 0 and AV1 Main: the
 * stream through ID3D11VideoDevice the way FFmpeg's d3d11va hands it over,
 * each shown frame copied to a staging texture and checked.
 *
 * The streams are parsed by vdpu383test's parsers (woa-rk3576
 * tools/vdpu383test, copied here), which produce the DXVA parameters
 * vdpu383test's --dxva-only runs build their registers from; the UMD,
 * given the same parameters through the D3D11 runtime, must build the
 * same registers (D3D10UMD_VDEC_REGLOG, tests/vdec-host/reglog.md5).
 *
 * What goes in each frame, as FFmpeg's dxva2_hevc.c, dxva2_vp9.c and
 * dxva2_av1.c fill it:
 *   HEVC  DXVA_PicParams_HEVC, DXVA_Qmatrix_HEVC (with scaling lists only),
 *         DXVA_Slice_HEVC_Short per slice, the slices behind 00 00 01
 *   VP9   DXVA_PicParams_VP9, one DXVA_Slice_VPx_Short, the whole frame
 *   AV1   DXVA_PicParams_AV1, DXVA_Tile_AV1 per tile, the tile data
 * The bitstream is padded with zeros to 128 bytes.
 *
 * Output as vdpu383test writes it, so that "output md5" can be compared
 * with the kits' FFmpeg references: I420, each frame at its own size
 * (VP9, AV1) or cropped (HEVC). HEVC Main 10 (a 10-bit stream): P010
 * textures, written out as FFmpeg's yuv420p10le (each sample in two
 * bytes, little-endian, the 10 bits at the bottom).
 *
 * The time from the first DecoderBeginFrame to the last frame read back
 * is printed as "decode time" (pictures per second), for comparing paths
 * (D3D10UMD_P010_CPU=1).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "hevcparse.h"
#include "vp9parse.h"
#include "av1parse.h"
#include "md5.h"
}
#include "codecs.h"
#include "vptest.h"

static const GUID ProfileH264 =
   { 0x1b81be68, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };
static const GUID ProfileHevcMain =
   { 0x5b11d51b, 0x2f4c, 0x4452, { 0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0 } };
static const GUID ProfileHevcMain10 =
   { 0x107af0e0, 0xef1a, 0x4d19, { 0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13 } };
static const GUID ProfileVp9Profile0 =
   { 0x463707f8, 0xa1d0, 0x4585, { 0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e } };
static const GUID ProfileVp9Profile2 =
   { 0xa4c749ef, 0x6ecf, 0x48aa, { 0x84, 0x48, 0x50, 0xa7, 0xa1, 0x16, 0x5f, 0xf7 } };
static const GUID ProfileAv1Profile0 =
   { 0xb8be4ccb, 0xcf53, 0x46ba, { 0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a } };

const char *
codec_profile_name(const GUID &g)
{
   if (IsEqualGUID(g, ProfileH264)) return "H.264 VLD no FGT";
   if (IsEqualGUID(g, ProfileHevcMain)) return "HEVC Main";
   if (IsEqualGUID(g, ProfileHevcMain10)) return "HEVC Main 10";
   if (IsEqualGUID(g, ProfileVp9Profile0)) return "VP9 profile 0";
   if (IsEqualGUID(g, ProfileVp9Profile2)) return "VP9 profile 2";
   if (IsEqualGUID(g, ProfileAv1Profile0)) return "AV1 Main";
   return "";
}

int
codec_kind(const uint8_t *data, size_t len)
{
   if (av1_probe(data, len))
      return CODEC_AV1;
   if (vp9_probe(data, len))
      return CODEC_VP9;
   if (hevc_probe(data, len))
      return CODEC_HEVC;
   return CODEC_H264;
}

#define MAX_SLOTS 20            /* HEVC_MAX_SLOTS, more than VP9's and AV1's 10 */

#pragma pack(push, 1)
struct SliceShort {             /* DXVA_Slice_HEVC_Short, DXVA_Slice_VPx_Short */
   UINT BSNALunitDataLocation;
   UINT SliceBytesInBuffer;
   USHORT wBadSliceChopping;
};
#pragma pack(pop)

struct CTest {
   ID3D11Device *dev;
   ID3D11DeviceContext *ctx;
   ID3D11VideoDevice *vdev;
   ID3D11VideoContext *vctx;
   ID3D11VideoDecoder *dec;
   ID3D11Texture2D *tex, *staging;
   ID3D11VideoDecoderOutputView *views[MAX_SLOTS];
   const GUID *guid;
   const char *name;
   DXGI_FORMAT format;          /* NV12, or P010 for HEVC Main 10 */
   unsigned slots, tex_w, tex_h;
   LARGE_INTEGER t_start;
   CodecOptions opt;

   unsigned slot_status[MAX_SLOTS];
   unsigned crop_l, crop_r, crop_t, crop_b, pic_w, pic_h;     /* HEVC */

   uint8_t *frame;
   size_t frame_size, ref_off;
   uint8_t *ref;
   size_t ref_len;
   FILE *out;
   Md5 total;

   unsigned pictures, decode_errors, frames_out, mismatches, first_mismatch;
   unsigned srv_frames, srv_bad;
   int failed;
};

static int
setup_decoder(CTest *t, unsigned sample_w, unsigned sample_h)
{
   D3D11_VIDEO_DECODER_DESC desc = {};
   D3D11_VIDEO_DECODER_CONFIG cfg = {}, pick = {};
   D3D11_TEXTURE2D_DESC td = {};
   UINT nc = 0, have = 0;
   BOOL ok = FALSE;
   HRESULT hr;

   const char *fname = t->format == DXGI_FORMAT_P010 ? "P010" : "NV12";
   if (FAILED(t->vdev->CheckVideoDecoderFormat(t->guid, t->format, &ok)) || !ok) {
      printf("%s: the adapter offers no decoder with %s output\n", t->name, fname);
      return 3;
   }
   t->tex_w = (sample_w + 15) & ~15u;
   t->tex_h = (sample_h + 15) & ~15u;
   desc.Guid = *t->guid;
   desc.SampleWidth = sample_w;
   desc.SampleHeight = sample_h;
   desc.OutputFormat = t->format;
   hr = t->vdev->GetVideoDecoderConfigCount(&desc, &nc);
   printf("%s decoder configs for %ux%u: %u (0x%08lx)\n", t->name, sample_w, sample_h, nc, (unsigned long)hr);
   for (UINT i = 0; i < nc; i++) {
      if (FAILED(t->vdev->GetVideoDecoderConfig(&desc, i, &cfg)))
         continue;
      printf("  config %u: ConfigBitstreamRaw %u\n", i, cfg.ConfigBitstreamRaw);
      if (cfg.ConfigBitstreamRaw == 1 && !have) {
         pick = cfg;
         have = 1;
      }
   }
   if (!have) {
      printf("no configuration with ConfigBitstreamRaw 1\n");
      return 1;
   }
   td.Width = t->tex_w;
   td.Height = t->tex_h;
   td.MipLevels = 1;
   td.ArraySize = t->slots;
   td.Format = t->format;
   td.SampleDesc.Count = 1;
   td.Usage = D3D11_USAGE_DEFAULT;
   td.BindFlags = D3D11_BIND_DECODER | (t->opt.srv ? D3D11_BIND_SHADER_RESOURCE : 0);
   hr = t->dev->CreateTexture2D(&td, NULL, &t->tex);
   printf("%s decoder texture array %ux%u x %u: 0x%08lx\n", fname, td.Width, td.Height, td.ArraySize,
          (unsigned long)hr);
   if (FAILED(hr))
      return 1;
   td.ArraySize = 1;
   td.Usage = D3D11_USAGE_STAGING;
   td.BindFlags = 0;
   td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   hr = t->dev->CreateTexture2D(&td, NULL, &t->staging);
   if (FAILED(hr)) {
      printf("%s staging texture: 0x%08lx\n", fname, (unsigned long)hr);
      return 1;
   }
   for (UINT i = 0; i < t->slots; i++) {
      D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vd = {};
      vd.DecodeProfile = *t->guid;
      vd.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
      vd.Texture2D.ArraySlice = i;
      hr = t->vdev->CreateVideoDecoderOutputView(t->tex, &vd, &t->views[i]);
      if (FAILED(hr)) {
         printf("output view %u: 0x%08lx\n", i, (unsigned long)hr);
         return 1;
      }
   }
   hr = t->vdev->CreateVideoDecoder(&desc, &pick, &t->dec);
   printf("CreateVideoDecoder %s: 0x%08lx\n", t->name, (unsigned long)hr);
   QueryPerformanceCounter(&t->t_start);
   return FAILED(hr) ? 1 : 0;
}

static HRESULT
fill_buffer(CTest *t, D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void *data, UINT size, UINT pad, UINT *written)
{
   void *p = NULL;
   UINT cap = 0;
   HRESULT hr = t->vctx->GetDecoderBuffer(t->dec, type, &cap, &p);
   if (FAILED(hr))
      return hr;
   if (size + pad > cap) {
      t->vctx->ReleaseDecoderBuffer(t->dec, type);
      printf("buffer type %u: %u bytes do not fit in %u\n", (unsigned)type, size + pad, cap);
      return E_OUTOFMEMORY;
   }
   memcpy(p, data, size);
   memset((uint8_t *)p + size, 0, pad);
   *written = size + pad;
   return t->vctx->ReleaseDecoderBuffer(t->dec, type);
}

/* One frame: picture parameters, matrix (or none), slice control, bitstream. */
/* Per-step time of submit() and output(), ms (printed after the run). */
static double g_ms_begin, g_ms_fill, g_ms_submit, g_ms_end, g_ms_out;
static double
step_ms(void)
{
   LARGE_INTEGER c, f;
   QueryPerformanceCounter(&c);
   QueryPerformanceFrequency(&f);
   return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static int
submit(CTest *t, unsigned slot, unsigned index, const void *pp, UINT pp_size, const void *qm, UINT qm_size,
       const void *slices, UINT slices_size, const uint8_t *bits, UINT bits_len)
{
   D3D11_VIDEO_DECODER_BUFFER_DESC bd[4] = {};
   UINT sz = 0, n = 0;
   HRESULT hr;

   if (slot >= t->slots)
      return -1;
   double s0 = step_ms(), s1, s2, s3;
   for (int tries = 0;; tries++) {
      hr = t->vctx->DecoderBeginFrame(t->dec, t->views[slot], 0, NULL);
      if (hr != E_PENDING || tries > 1000)
         break;
      Sleep(1);
   }
   if (FAILED(hr)) {
      printf("pic %u: DecoderBeginFrame 0x%08lx\n", index, (unsigned long)hr);
      return -1;
   }
   s1 = step_ms();
   hr = fill_buffer(t, D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, pp, pp_size, 0, &sz);
   bd[n].BufferType = D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS;
   bd[n++].DataSize = sz;
   if (SUCCEEDED(hr) && qm) {
      hr = fill_buffer(t, D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, qm, qm_size, 0, &sz);
      bd[n].BufferType = D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX;
      bd[n++].DataSize = sz;
   }
   if (SUCCEEDED(hr)) {
      hr = fill_buffer(t, D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, slices, slices_size, 0, &sz);
      bd[n].BufferType = D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL;
      bd[n++].DataSize = sz;
   }
   if (SUCCEEDED(hr)) {
      UINT pad = (128 - (bits_len & 127)) & 127;
      hr = fill_buffer(t, D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, bits, bits_len, pad, &sz);
      bd[n].BufferType = D3D11_VIDEO_DECODER_BUFFER_BITSTREAM;
      bd[n++].DataSize = sz;
   }
   s2 = step_ms();
   if (SUCCEEDED(hr))
      hr = t->vctx->SubmitDecoderBuffers(t->dec, n, bd);
   s3 = step_ms();
   HRESULT end = t->vctx->DecoderEndFrame(t->dec);
   double s4 = step_ms();
   g_ms_begin += s1 - s0;
   g_ms_fill += s2 - s1;
   g_ms_submit += s3 - s2;
   g_ms_end += s4 - s3;
   t->pictures++;
   if (FAILED(hr) || FAILED(end)) {
      t->decode_errors++;
      printf("pic %u: submit 0x%08lx, end 0x%08lx\n", index, (unsigned long)hr, (unsigned long)end);
      return -1;
   }
   return 0;
}

/*
 * --srv with P010: the slice read through R16_UNORM and R16G16_UNORM views
 * (as a player's shaders read it) into an R16G16B16A16_UNORM target, each
 * sample compared with the frame read through the staging copy (yuv420p10le
 * in frame16). 0 match, 2 mismatch, 1 setup failed.
 */
static int
check_p010_planes(CTest *t, unsigned slot, unsigned x0, unsigned y0, unsigned w, unsigned h,
                  const uint16_t *frame16)
{
   static const char vs_src[] =
      "float4 main(uint id : SV_VertexID) : SV_Position {\n"
      "   float2 p = float2((id << 1) & 2, id & 2);\n"
      "   return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
      "}\n";
   static const char ps_src[] =
      "Texture2DArray<float> ty : register(t0);\n"
      "Texture2DArray<float2> tc : register(t1);\n"
      "float4 main(float4 pos : SV_Position) : SV_Target {\n"
      "   int2 p = int2(pos.xy);\n"
      "   float2 c = tc.Load(int4(p / 2, 0, 0));\n"
      "   return float4(ty.Load(int4(p, 0, 0)), c.x, c.y, 1);\n"
      "}\n";
   static ID3D11VertexShader *vs;
   static ID3D11PixelShader *ps;
   ID3D11ShaderResourceView *srv[2] = {};
   ID3D11Texture2D *rt = NULL, *st = NULL;
   ID3D11RenderTargetView *rtv = NULL;
   D3D11_TEXTURE2D_DESC d = {};
   D3D11_MAPPED_SUBRESOURCE m;
   int rc = 1;

   if (!vs) {
      ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
      if (FAILED(D3DCompile(vs_src, sizeof vs_src - 1, "vs", NULL, NULL, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
          FAILED(D3DCompile(ps_src, sizeof ps_src - 1, "ps", NULL, NULL, "main", "ps_4_0", 0, 0, &psb, &err))) {
         printf("P010 plane views: D3DCompile: %s\n", err ? (const char *)err->GetBufferPointer() : "failed");
         return 1;
      }
      t->dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), NULL, &vs);
      t->dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), NULL, &ps);
      vsb->Release();
      psb->Release();
      if (!vs || !ps)
         return 1;
   }
   for (int i = 0; i < 2; i++) {
      D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
      sd.Format = i ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R16_UNORM;
      sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
      sd.Texture2DArray.MipLevels = 1;
      sd.Texture2DArray.FirstArraySlice = slot;
      sd.Texture2DArray.ArraySize = 1;
      HRESULT hr = t->dev->CreateShaderResourceView(t->tex, &sd, &srv[i]);
      if (FAILED(hr)) {
         printf("P010 slice %u as %s view: 0x%08lx\n", slot, i ? "R16G16_UNORM" : "R16_UNORM", (unsigned long)hr);
         goto done;
      }
   }
   d.Width = t->tex_w;
   d.Height = t->tex_h;
   d.MipLevels = 1;
   d.ArraySize = 1;
   d.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
   d.SampleDesc.Count = 1;
   d.Usage = D3D11_USAGE_DEFAULT;
   d.BindFlags = D3D11_BIND_RENDER_TARGET;
   if (FAILED(t->dev->CreateTexture2D(&d, NULL, &rt)) || FAILED(t->dev->CreateRenderTargetView(rt, NULL, &rtv)))
      goto done;
   d.Usage = D3D11_USAGE_STAGING;
   d.BindFlags = 0;
   d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   if (FAILED(t->dev->CreateTexture2D(&d, NULL, &st)))
      goto done;
   {
      D3D11_VIEWPORT vp = { 0, 0, (float)t->tex_w, (float)t->tex_h, 0, 1 };
      t->ctx->OMSetRenderTargets(1, &rtv, NULL);
      t->ctx->RSSetViewports(1, &vp);
      t->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      t->ctx->IASetInputLayout(NULL);
      t->ctx->VSSetShader(vs, NULL, 0);
      t->ctx->PSSetShader(ps, NULL, 0);
      t->ctx->PSSetShaderResources(0, 2, srv);
      t->ctx->Draw(3, 0);
      ID3D11ShaderResourceView *none[2] = {};
      t->ctx->PSSetShaderResources(0, 2, none);
      t->ctx->OMSetRenderTargets(0, NULL, NULL);
      t->ctx->CopyResource(st, rt);
   }
   if (FAILED(t->ctx->Map(st, 0, D3D11_MAP_READ, 0, &m)))
      goto done;
   {
      const unsigned cw = w / 2, ch = h / 2;
      const uint16_t *fu = frame16 + (size_t)w * h, *fv = fu + (size_t)cw * ch;
      unsigned bad = 0;
      for (unsigned y = 0; y < (h & ~1u); y++)
         for (unsigned x = 0; x < (w & ~1u); x++) {
            const uint16_t *p = (const uint16_t *)((const uint8_t *)m.pData + (size_t)(y + y0) * m.RowPitch) +
                                (size_t)(x + x0) * 4;
            const unsigned wy = frame16[(size_t)y * w + x] << 6;
            const unsigned wu = fu[(size_t)(y / 2) * cw + x / 2] << 6, wv = fv[(size_t)(y / 2) * cw + x / 2] << 6;
            if (p[0] != wy || p[1] != wu || p[2] != wv) {
               if (!bad++)
                  printf("P010 plane views, slice %u at %u,%u: got Y %u Cb %u Cr %u, want %u %u %u\n", slot,
                         x + x0, y + y0, p[0], p[1], p[2], wy, wu, wv);
            }
         }
      t->ctx->Unmap(st, 0);
      rc = bad ? 2 : 0;
   }
done:
   if (rtv) rtv->Release();
   if (rt) rt->Release();
   if (st) st->Release();
   for (int i = 0; i < 2; i++)
      if (srv[i])
         srv[i]->Release();
   return rc;
}

/* A shown frame: the w x h part at (x0, y0) of slice slot, as I420. */
static void
output_body(CTest *t, int slot, unsigned x0, unsigned y0, unsigned w, unsigned h, unsigned index)
{
   D3D11_MAPPED_SUBRESOURCE m;
   unsigned cw = (w + 1) / 2, ch = (h + 1) / 2;
   const unsigned bps = t->format == DXGI_FORMAT_P010 ? 2 : 1;     /* bytes a sample */
   size_t fsize = ((size_t)w * h + 2 * (size_t)cw * ch) * bps;
   HRESULT hr;

   if (!t->dec || slot < 0 || (unsigned)slot >= t->slots)
      return;
   t->ctx->CopySubresourceRegion(t->staging, 0, 0, 0, 0, t->tex, (UINT)slot, NULL);
   hr = t->ctx->Map(t->staging, 0, D3D11_MAP_READ, 0, &m);
   if (FAILED(hr)) {
      printf("frame %u: Map 0x%08lx\n", t->frames_out, (unsigned long)hr);
      t->mismatches++;
      t->frames_out++;
      return;
   }
   if (t->frame_size < fsize) {
      free(t->frame);
      t->frame = (uint8_t *)malloc(fsize);
      t->frame_size = fsize;
   }
   const uint8_t *s = (const uint8_t *)m.pData;
   const uint8_t *c = s + (size_t)m.RowPitch * t->tex_h;
   uint8_t *p = t->frame;
   if (bps == 2) {
      /* P010 to yuv420p10le */
      uint16_t *o = (uint16_t *)t->frame, *ou = o + (size_t)w * h, *ov = ou + (size_t)cw * ch;
      for (unsigned y = 0; y < h; y++) {
         const uint16_t *row = (const uint16_t *)(s + (size_t)(y + y0) * m.RowPitch) + x0;
         for (unsigned x = 0; x < w; x++)
            *o++ = (uint16_t)(row[x] >> 6);
      }
      for (unsigned y = 0; y < ch; y++) {
         const uint16_t *row = (const uint16_t *)(c + (size_t)(y + y0 / 2) * m.RowPitch) + x0;
         for (unsigned x = 0; x < cw; x++) {
            ou[y * cw + x] = (uint16_t)(row[2 * x] >> 6);
            ov[y * cw + x] = (uint16_t)(row[2 * x + 1] >> 6);
         }
      }
   } else {
      for (unsigned y = 0; y < h; y++, p += w)
         memcpy(p, s + (size_t)(y + y0) * m.RowPitch + x0, w);
      uint8_t *u = p, *v = p + (size_t)cw * ch;
      for (unsigned y = 0; y < ch; y++)
         for (unsigned x = 0; x < cw; x++) {
            const uint8_t *q = c + (size_t)(y + y0 / 2) * m.RowPitch + (x + x0 / 2) * 2;
            u[y * cw + x] = q[0];
            v[y * cw + x] = q[1];
         }
   }
   t->ctx->Unmap(t->staging, 0);

   md5_update(&t->total, t->frame, fsize);
   if (t->out)
      fwrite(t->frame, 1, fsize, t->out);
   if (t->opt.srv) {
      int src = bps == 2 ? check_p010_planes(t, (unsigned)slot, x0, y0, w, h, (const uint16_t *)t->frame) : -1;
      if (bps == 1) {
         ID3D11ShaderResourceView *srv[2] = {};
         src = vp_make_plane_views(t->dev, t->tex, (UINT)slot, srv) ? 1
             : vp_check_plane_views(t->dev, t->ctx, srv, (UINT)slot, t->tex_w, t->tex_h, x0, y0, w, h, t->frame);
         for (int i = 0; i < 2; i++)
            if (srv[i])
               srv[i]->Release();
      }
      t->srv_frames++;
      if (src) {
         t->srv_bad++;
         if (t->srv_bad <= 3)
            printf("frame %u (pic %u, slot %d): plane views %s\n", t->frames_out, index, slot,
                   src == 2 ? "MISMATCH" : "failed");
      }
   }
   if (t->opt.fake && bps == 1) {
      uint8_t ly = (uint8_t)t->slot_status[slot], lu = vdec_fake_cb((unsigned)slot),
              lv = vdec_fake_cr((unsigned)slot);
      size_t bad = 0, ysz = (size_t)w * h, usz = (size_t)cw * ch;
      for (size_t i = 0; i < fsize; i++)
         if (t->frame[i] != (i < ysz ? ly : i < ysz + usz ? lu : lv))
            bad++;
      if (bad) {
         if (!t->mismatches++)
            t->first_mismatch = t->frames_out;
         printf("frame %4u (pic %u, slot %d): %zu bytes not the fake decoder's pattern\n", t->frames_out,
                index, slot, bad);
      }
   } else if (t->ref) {
      if (t->ref_off + fsize > t->ref_len || memcmp(t->ref + t->ref_off, t->frame, fsize)) {
         if (!t->mismatches++)
            t->first_mismatch = t->frames_out;
         printf("frame %4u (pic %u): MISMATCH\n", t->frames_out, index);
      }
      t->ref_off += fsize;
   }
   t->frames_out++;
}

/* output() timed; VDECTEST_NO_READBACK=1 skips the read-back (a player shows
 * the texture and reads nothing back). */
static void
output(CTest *t, int slot, unsigned x0, unsigned y0, unsigned w, unsigned h, unsigned index)
{
   static int skip = -1;
   if (skip < 0)
      skip = getenv("VDECTEST_NO_READBACK") != NULL;
   if (skip) {
      t->frames_out++;
      return;
   }
   double t0 = step_ms();
   output_body(t, slot, x0, y0, w, h, index);
   g_ms_out += step_ms() - t0;
}

/* ----------------------------------------------------------------- HEVC */

static int
hevc_decode(void *ctx, const HevcPicture *pic)
{
   CTest *t = (CTest *)ctx;
   V383_DXVA_PicParams_HEVC pp = pic->pp;
   SliceShort slices[600];
   unsigned ns = 0, slot = V383_PIC_INDEX(pp.CurrPic);

   if (!t->dec) {
      if (V383_HEVC_BIT_DEPTH_LUMA_MINUS8(&pp)) {
         t->guid = &ProfileHevcMain10;
         t->name = "HEVC Main 10";
         t->format = DXGI_FORMAT_P010;
      }
      int rc = setup_decoder(t, pic->width, pic->height);
      if (rc) {
         t->failed = rc;
         return -1;
      }
   }
   t->crop_l = pic->crop_left;
   t->crop_r = pic->crop_right;
   t->crop_t = pic->crop_top;
   t->crop_b = pic->crop_bottom;
   t->pic_w = pic->width;
   t->pic_h = pic->height;
   for (size_t i = 0; i + 3 <= pic->stream_len && ns < 600; i++) {
      if (pic->stream[i] == 0 && pic->stream[i + 1] == 0 && pic->stream[i + 2] == 1) {
         if (ns)
            slices[ns - 1].SliceBytesInBuffer = (UINT)i - slices[ns - 1].BSNALunitDataLocation;
         slices[ns].BSNALunitDataLocation = (UINT)i;
         slices[ns].SliceBytesInBuffer = 0;
         slices[ns].wBadSliceChopping = 0;
         ns++;
         i += 2;
      }
   }
   if (ns)
      slices[ns - 1].SliceBytesInBuffer = (UINT)pic->stream_len - slices[ns - 1].BSNALunitDataLocation;
   pp.StatusReportFeedbackNumber = pic->decode_index + 1;
   if (slot < MAX_SLOTS)
      t->slot_status[slot] = pp.StatusReportFeedbackNumber;
   return submit(t, slot, pic->decode_index, &pp, sizeof pp,
                 V383_HEVC_SCALING_LIST_ENABLED(&pp) ? &pic->qm : NULL, sizeof pic->qm, slices,
                 ns * sizeof slices[0], pic->stream, (UINT)pic->stream_len);
}

static void
hevc_output(void *ctx, int slot, unsigned decode_index, int poc)
{
   CTest *t = (CTest *)ctx;
   (void)poc;
   output(t, slot, t->crop_l, t->crop_t, t->pic_w - t->crop_l - t->crop_r, t->pic_h - t->crop_t - t->crop_b,
          decode_index);
}

/* ------------------------------------------------------------------ VP9 */

static int
vp9_decode(void *ctx, const Vp9Picture *pic)
{
   CTest *t = (CTest *)ctx;
   V383_DXVA_PicParams_VP9 pp = pic->pp;
   SliceShort sl = { 0, (UINT)pic->len, 0 };
   unsigned slot = V383_PIC_INDEX(pp.CurrPic);

   pp.StatusReportFeedbackNumber = pic->decode_index + 1;
   if (slot < MAX_SLOTS)
      t->slot_status[slot] = pp.StatusReportFeedbackNumber;
   return submit(t, slot, pic->decode_index, &pp, sizeof pp, NULL, 0, &sl, sizeof sl, pic->data, (UINT)pic->len);
}

static void
vpx_output(void *ctx, int slot, unsigned w, unsigned h, unsigned decode_index, int existing)
{
   (void)existing;
   output((CTest *)ctx, slot, 0, 0, w, h, decode_index);
}

/* ------------------------------------------------------------------ AV1 */

static int
av1_decode(void *ctx, const Av1Picture *pic)
{
   CTest *t = (CTest *)ctx;
   V383_DXVA_PicParams_AV1 pp = pic->pp;
   unsigned slot = pp.CurrPicTextureIndex, end = 0;

   for (unsigned i = 0; i < pic->num_tiles; i++)
      if (pic->tiles[i].DataOffset + pic->tiles[i].DataSize > end)
         end = pic->tiles[i].DataOffset + pic->tiles[i].DataSize;
   pp.StatusReportFeedbackNumber = pic->decode_index + 1;
   if (slot < MAX_SLOTS)
      t->slot_status[slot] = pp.StatusReportFeedbackNumber;
   return submit(t, slot, pic->decode_index, &pp, sizeof pp, NULL, 0, pic->tiles,
                 pic->num_tiles * sizeof pic->tiles[0], pic->tile_data, end);
}

/* ----------------------------------------------------------------- run */

static uint8_t *
read_whole(const char *path, size_t *len)
{
   FILE *f = fopen(path, "rb");
   uint8_t *d;
   long n;

   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   n = ftell(f);
   fseek(f, 0, SEEK_SET);
   d = (uint8_t *)malloc(n > 0 ? (size_t)n : 1);
   if (d && fread(d, 1, (size_t)n, f) != (size_t)n) {
      free(d);
      d = NULL;
   }
   fclose(f);
   *len = (size_t)n;
   return d;
}

int
codec_run(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11VideoDevice *vdev, ID3D11VideoContext *vctx,
          int kind, const uint8_t *data, size_t len, const CodecOptions *opt)
{
   CTest *t = (CTest *)calloc(1, sizeof *t);
   int prc = 0, rc = 0;
   char hex[33];

   t->dev = dev;
   t->ctx = ctx;
   t->vdev = vdev;
   t->vctx = vctx;
   t->opt = *opt;
   t->format = DXGI_FORMAT_NV12;
   if (opt->ref && !(t->ref = read_whole(opt->ref, &t->ref_len))) {
      fprintf(stderr, "cannot read %s\n", opt->ref);
      return 1;
   }
   if (opt->out && !(t->out = fopen(opt->out, "wb"))) {
      fprintf(stderr, "cannot write %s\n", opt->out);
      return 1;
   }
   md5_init(&t->total);

   if (kind == CODEC_HEVC) {
      HevcParser *p = (HevcParser *)calloc(1, sizeof *p);
      t->guid = &ProfileHevcMain;
      t->name = "HEVC Main";
      t->slots = HEVC_MAX_SLOTS;
      hevc_init(p, hevc_output, t);
      prc = hevc_run(p, data, len, opt->max_pictures, hevc_decode, t);
      if (prc)
         printf("stream error: %s\n", p->err);
      hevc_free(p);
      free(p);
   } else if (kind == CODEC_VP9) {
      Vp9Parser *p = (Vp9Parser *)calloc(1, sizeof *p);
      t->guid = &ProfileVp9Profile0;
      t->name = "VP9 profile 0";
      t->slots = VP9_MAX_SLOTS;
      vp9_init(p, NULL, NULL);
      prc = vp9_run(p, data, len, opt->max_pictures, NULL, NULL);
      if (!prc && p->max_bit_depth > 8) {
         printf("VP9: %u-bit stream; this decoder takes profile 0 (8 bit) only\n", p->max_bit_depth);
         free(p);
         rc = 3;
         goto done;
      }
      /* The decoder for the stream's largest frame, as FFmpeg sizes it from
       * the first, and vdpu383test from the largest (one size here). */
      if (!prc && (rc = setup_decoder(t, p->max_width, p->max_height)) != 0) {
         free(p);
         goto done;
      }
      vp9_init(p, vpx_output, t);
      p->dxva_only = 1;         /* frame_context_idx 0 on intra frames, as FFmpeg and Chromium */
      if (!prc)
         prc = vp9_run(p, data, len, opt->max_pictures, vp9_decode, t);
      if (prc)
         printf("stream error: %s\n", p->err);
      free(p);
   } else {
      Av1Parser *p = (Av1Parser *)calloc(1, sizeof *p);
      t->guid = &ProfileAv1Profile0;
      t->name = "AV1 Main";
      t->slots = AV1_MAX_SLOTS;
      av1_init(p, NULL, NULL);
      prc = av1_run(p, data, len, opt->max_pictures, NULL, NULL);
      if (!prc && p->max_bit_depth > 8) {
         printf("AV1: %u-bit stream; this decoder takes 8 bit only\n", p->max_bit_depth);
         av1_free(p);
         free(p);
         rc = 3;
         goto done;
      }
      if (!prc && (rc = setup_decoder(t, p->max_width, p->max_height)) != 0) {
         av1_free(p);
         free(p);
         goto done;
      }
      av1_init(p, vpx_output, t);
      if (!prc)
         prc = av1_run(p, data, len, opt->max_pictures, av1_decode, t);
      if (prc)
         printf("stream error: %s\n", p->err);
      av1_free(p);
      free(p);
   }
   if (t->failed) {
      rc = t->failed;
      goto done;
   }

   md5_final(&t->total, hex);
   printf("%s: pictures %u, frames out %u, decode errors %u\n", t->name, t->pictures, t->frames_out,
          t->decode_errors);
   if (t->t_start.QuadPart && t->pictures) {
      LARGE_INTEGER now, f;
      QueryPerformanceCounter(&now);
      QueryPerformanceFrequency(&f);
      double ms = (double)(now.QuadPart - t->t_start.QuadPart) * 1000.0 / (double)f.QuadPart;
      printf("decode time %.0f ms, %.2f ms a picture (%.1f pictures/s), with the read-backs\n", ms,
             ms / t->pictures, t->pictures * 1000.0 / ms);
   }
   if (t->pictures)
      printf("per picture: BeginFrame %.2f ms, buffers %.2f ms, SubmitDecoderBuffers %.2f ms, EndFrame %.2f ms; "
             "read-back %.2f ms a frame\n", g_ms_begin / t->pictures, g_ms_fill / t->pictures,
             g_ms_submit / t->pictures, g_ms_end / t->pictures, t->frames_out ? g_ms_out / t->frames_out : 0.0);
   printf("output md5 %s\n", hex);
   if (t->opt.fake || t->ref) {
      printf("%s: %s", t->opt.fake ? "fake pattern" : "reference",
             (t->mismatches || (t->ref && t->ref_off != t->ref_len)) ? "MISMATCH" : "MATCH");
      if (t->mismatches)
         printf(", %u frames differ, first at output frame %u", t->mismatches, t->first_mismatch);
      else if (t->ref && t->ref_off != t->ref_len)
         printf(" (the reference has %zu bytes more)", t->ref_len - t->ref_off);
      printf("\n");
   }
   if (t->opt.srv)
      printf("plane views: %u frames read through them, %s (%u differ)\n", t->srv_frames,
             t->srv_bad ? "MISMATCH" : "MATCH", t->srv_bad);
   rc = (prc || t->decode_errors || t->mismatches || t->srv_bad || !t->frames_out ||
         (t->ref && t->ref_off != t->ref_len)) ? 2 : 0;

done:
   if (t->out)
      fclose(t->out);
   for (unsigned i = 0; i < MAX_SLOTS; i++)
      if (t->views[i])
         t->views[i]->Release();
   if (t->dec)
      t->dec->Release();
   if (t->tex)
      t->tex->Release();
   if (t->staging)
      t->staging->Release();
   free(t->frame);
   free(t->ref);
   free(t);
   return rc;
}
