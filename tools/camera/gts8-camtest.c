// SPDX-License-Identifier: BSD-2-Clause-Patent
// gts8-camtest [OUT.png]: open the kernel's Gts8Camera service (package/Gts8TouchProbe.cpp, gts8-cam=5), stream for a few seconds so
// auto exposure settles, take the newest complete frame (1000x748 RAW10, MIPI packed, GRBG), demosaic it (each 2x2 cell one RGB pixel,
// 500x374), gray-world white balance, gamma 2.2, and write a PNG (default ~/Desktop/gts8-camera.png).
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <IOKit/IOKitLib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint64_t info(io_connect_t c, uint64_t out[6]) {
  uint32_t n = 6;
  kern_return_t kr = IOConnectCallScalarMethod(c, 2, NULL, 0, out, &n);
  return kr == KERN_SUCCESS ? out[0] : ~0ull;
}

int main(int argc, char **argv) {
  char path[1024];
  if (argc > 1) snprintf(path, sizeof path, "%s", argv[1]);
  else snprintf(path, sizeof path, "%s/Desktop/gts8-camera.png", getenv("HOME") ? getenv("HOME") : "/tmp");
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("Gts8Camera"));
  if (!s) { fprintf(stderr, "no Gts8Camera service (boot with gts8-cam=5)\n"); return 1; }
  io_connect_t c = 0;
  kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &c);
  IOObjectRelease(s);
  if (kr) { fprintf(stderr, "IOServiceOpen: 0x%x\n", kr); return 1; }
  mach_vm_address_t addr = 0; mach_vm_size_t size = 0;
  kr = IOConnectMapMemory64(c, 0, mach_task_self(), &addr, &size, kIOMapAnywhere | kIOMapReadOnly);
  if (kr) { fprintf(stderr, "map: 0x%x\n", kr); return 1; }
  kr = IOConnectCallScalarMethod(c, 0, NULL, 0, NULL, NULL);
  if (kr) { fprintf(stderr, "start: 0x%x\n", kr); return 1; }
  printf("streaming...\n");
  uint64_t in[6] = {0};
  int seconds = 4;
  for (int i = 0; i < seconds * 10; ++i) { usleep(100000); info(c, in); }
  printf("frames %llu, %llux%llu stride %llu\n", in[5], in[1], in[2], in[3]);
  const unsigned W = (unsigned)in[1], H = (unsigned)in[2], S = (unsigned)in[3];
  if (!in[5] || !W || !H || (uint64_t)S * H > size) { fprintf(stderr, "no frames arrived\n"); IOConnectCallScalarMethod(c, 1, NULL, 0, NULL, NULL); return 1; }
  uint8_t *raw = malloc((size_t)S * H);
  for (int tries = 0; tries < 50; ++tries) {
    uint64_t a = info(c, in);
    if (a & 1) { usleep(2000); continue; }
    memcpy(raw, (const void *)addr, (size_t)S * H);
    uint64_t b = info(c, in);
    if (a == b) break;
  }
  IOConnectCallScalarMethod(c, 1, NULL, 0, NULL, NULL);
  // 8-bit MSBs: pixel x of a line at byte (x / 4) * 5 + x % 4. GRBG: (0,0) G, (1,0) R, (0,1) B, (1,1) G. Black level 64/1023.
  const unsigned w = W / 2, h = H / 2;
  float *rgb = malloc(sizeof(float) * 3 * w * h);
  double sr = 0, sg = 0, sb = 0;
  for (unsigned y = 0; y < h; ++y)
    for (unsigned x = 0; x < w; ++x) {
      const uint8_t *l0 = raw + (size_t)(2 * y) * S, *l1 = raw + (size_t)(2 * y + 1) * S;
      unsigned x0 = 2 * x, x1 = 2 * x + 1;
#define P(l, xx) ((float)(l)[((xx) / 4) * 5 + (xx) % 4])
      float g = (P(l0, x0) + P(l1, x1)) / 2 - 16, r = P(l0, x1) - 16, b = P(l1, x0) - 16;
      if (r < 0) r = 0; if (g < 0) g = 0; if (b < 0) b = 0;
      float *o = rgb + 3 * ((size_t)y * w + x);
      o[0] = r; o[1] = g; o[2] = b; sr += r; sg += g; sb += b;
    }
  float kr_ = sr > 0 ? (float)(sg / sr) : 1, kb = sb > 0 ? (float)(sg / sb) : 1;
  float peak = 1;
  for (size_t i = 0; i < (size_t)w * h; ++i) {
    rgb[3 * i] *= kr_; rgb[3 * i + 2] *= kb;
    for (int k = 0; k < 3; ++k) if (rgb[3 * i + k] > peak) peak = rgb[3 * i + k];
  }
  uint8_t *px = malloc((size_t)w * h * 4);
  for (size_t i = 0; i < (size_t)w * h; ++i) {
    for (int k = 0; k < 3; ++k) { float v = rgb[3 * i + k] / peak; px[4 * i + k] = (uint8_t)(255.0f * powf(v < 0 ? 0 : v, 1 / 2.2f)); }
    px[4 * i + 3] = 255;
  }
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(px, w, h, 8, w * 4, cs, kCGImageAlphaNoneSkipLast);
  CGImageRef img = CGBitmapContextCreateImage(ctx);
  CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
  CGImageDestinationRef d = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
  if (!d) { fprintf(stderr, "cannot write %s\n", path); return 1; }
  CGImageDestinationAddImage(d, img, NULL);
  bool ok = CGImageDestinationFinalize(d);
  printf("%s %s (%ux%u, white balance r %.2f b %.2f)\n", ok ? "wrote" : "failed to write", path, w, h, kr_, kb);
  return ok ? 0 : 1;
}
