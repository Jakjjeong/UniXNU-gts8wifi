#!/usr/bin/env python3
"""The Tab S8's changes to UniXNU's Turnip and Adreno Metal plugin build, from tabs8-dataseed's gpu-addon.yml (iPadOS 17):

  apply.py UNIXNU

Turnip linked with chained fixups (scripts/macho-self-bind-weak-imports.py refuses an image without LC_DYLD_CHAINED_FIXUPS); the
plugin's problem hook in the render server too; a refused render pipeline made again unblended on an extended-range attachment
(XRFLAT) or without its fragment function (FB); and metal2vulkan's extended-range color fetch (0015-*.patch beside this script),
recorded after UniXNU's own translator patches."""
import shutil
import sys
from pathlib import Path

root = Path(sys.argv[1])
here = Path(__file__).resolve().parent


def replace(path, old, new):
    p = root / path
    s = p.read_text()
    if s.count(old) != 1:
        raise SystemExit('anchor changed in ' + path)
    p.write_text(s.replace(old, new, 1))
    print('patched', path)


replace('scripts/build-turnip-darwin.py',
        "''.join('%s = %r\\n' % (k, flags) for k in ('c_args', 'cpp_args', 'objc_args', 'c_link_args', 'cpp_link_args',\n"
        "                                                    'objc_link_args'))",
        "''.join('%s = %r\\n' % (k, flags) for k in ('c_args', 'cpp_args', 'objc_args')) + "
        "''.join('%s = %r\\n' % (k, flags + ['-Wl,-fixup_chains']) for k in ('c_link_args', 'cpp_link_args', 'objc_link_args'))")

old = "        gpu->mark(0x6802);\n"
replace('drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm', old, old + (
    "        gClientPort = port;\n"
    "        native_bridge_metal_problem_hook = [](const char *problem) {\n"
    "            Gpu *g = makeGpu(gClientPort);\n"
    "            if (!g || !problem) return;\n"
    "            const size_t length = strlen(problem);\n"
    "            for (size_t at = 0; at < length && at < 360; at += 60) {char row[64]; snprintf(row, sizeof row, \"%.60s\", problem + at); streamText(*g, row);}\n"
    "        };\n"))

old = " NmbRenderPipeline *handle=nmb_render_pipeline_new_with_options(gDevice,p,&creation);gTimePipeline.add(pipelineBegan);\n"
replace('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', old, old + (
    " NSString *firstWhy=handle?nil:lastError();\n"
    " if(!handle) {\n"
    "  // A blend into an extended-range attachment (BGR10_XR and kin), which metal2vulkan does not build: made unblended.\n"
    "  bool blendsXR=false;\n"
    "  for(unsigned i=0;i<8;i++){const unsigned long f=(unsigned long)d.colorAttachments[i].pixelFormat;if(d.colorAttachments[i].blendingEnabled && f>=550 && f<=555)blendsXR=true;}\n"
    "  if(blendsXR) {\n"
    "   MTLRenderPipelineDescriptor *flat=[d copy];\n"
    "   for(unsigned i=0;i<8;i++){const unsigned long f=(unsigned long)flat.colorAttachments[i].pixelFormat;if(f>=550 && f<=555)flat.colorAttachments[i].blendingEnabled=NO;}\n"
    "   auto *q=new NBRenderDescriptor();NSError *flatError=nil;\n"
    "   if(renderDescriptor(flat,q,&flatError))handle=nmb_render_pipeline_new_with_options(gDevice,q,&creation);\n"
    "   delete q;\n"
    "   if(handle)noteProblem([NSString stringWithFormat:@\"XRFLAT %@\",d.fragmentFunction.name]);\n"
    "  }\n"
    " }\n"
    " if(!handle && d.fragmentFunction) {\n"
    "  NSString *why=firstWhy?:lastError();\n"
    "  MTLRenderPipelineDescriptor *bare=[d copy];bare.fragmentFunction=nil;\n"
    "  auto *q=new NBRenderDescriptor();NSError *bareError=nil;\n"
    "  if(renderDescriptor(bare,q,&bareError))handle=nmb_render_pipeline_new_with_options(gDevice,q,&creation);\n"
    "  delete q;\n"
    "  NSMutableString *formats=[NSMutableString string];\n"
    "  for(unsigned i=0;i<8;i++){MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];if(a.pixelFormat!=MTLPixelFormatInvalid)[formats appendFormat:@\"c%u=%lu%@ \",i,(unsigned long)a.pixelFormat,a.blendingEnabled?@\"b\":@\"\"];}\n"
    "  NSRange at=[why rangeOfString:@\"location:\"];\n"
    "  NSString *tail=at.location==NSNotFound?why:[why substringFromIndex:at.location+9];\n"
    "  tail=[tail stringByReplacingOccurrencesOfString:@\"Metadata { \" withString:@\"\"];\n"
    "  noteProblem([NSString stringWithFormat:@\"FB%d %@ %@| %@\",handle?1:0,d.fragmentFunction.name,formats,tail]);\n"
    " }\n"))

old = "    '0014-runtime-m65-compact-descriptor-pool-and-slabs.patch',\n"
replace('scripts/build-adreno-metal-bridge.py', old, old + "    '0015-gts8-extended-range-color-fetch.patch',\n")
shutil.copy(here / '0015-gts8-extended-range-color-fetch.patch', root / 'drivers/AdrenoMetal/bridge/patches/')

# gts8-rotate (NativeLegacyDisplay.cpp, the kernel side): the display the OS sees is the panel turned a quarter; an offered BGRA frame
# carries the rotation in bits 8-9 of its format (1: frame (x, y) to panel column H-1-y of panel row x; 3: to panel column y of panel row
# W-1-x, for a W x H frame on an H x W panel). The one GPU copy writes it turned: scanout_opaque takes the rotation in bits 30-31 of its
# height word. Without these the plugin refuses such a frame and the display driver's CPU copy (also turned) takes over.
old = "        if (!ready()) return kBadScanout;\n"
replace('drivers/AdrenoMetal/GpuScanoutPresenter.h', old, old + "        if ((frame.format >> 8) & 3) return rotated(frame, (frame.format >> 8) & 3);\n")
old = "    // A half-float frame: one thread per pixel, 16 x 8 threads a group (the kernel skips threads past the edges).\n"
replace('drivers/AdrenoMetal/GpuScanoutPresenter.h', old, (
    "    // gts8-rotate: a BGRA frame W x H onto the H x W scanout, turned by the kernel scanout_opaque (one thread per frame pixel).\n"
    "    Result rotated(const Frame &frame, uint32_t rotation) {\n"
    "        const size_t page = (size_t)getpagesize(), row = (size_t)frame.width * 4;\n"
    "        if ((rotation != 1 && rotation != 3) || (frame.format & 0xff) != NGP_BGRX8888 || (frame.format >> 10) || !frame.base ||\n"
    "            ((uintptr_t)frame.base & (page - 1)) || !frame.bytes || (frame.bytes & (page - 1)) ||\n"
    "            frame.width != scanout_.height || frame.height != scanout_.width || frame.stride < row || (frame.stride & 3) ||\n"
    "            (scanout_.stride & 3) || frame.height >= (1u << 30) || frame.stride * (frame.height - 1) + row > frame.bytes) return kBadFrame;\n"
    "        if (!pipeline(opaque_, opaqueFailed_, @\"scanout_opaque\")) return kNoResource;\n"
    "        id<MTLBuffer> source = sourceFor(frame);\n"
    "        if (!source) return kNoResource;\n"
    "        id<MTLCommandBuffer> commands = [queue_ commandBuffer];\n"
    "        id<MTLComputeCommandEncoder> encoder = commands ? [commands computeCommandEncoder] : nil;\n"
    "        if (!encoder) return kNoResource;\n"
    "        const uint32_t params[4] = {frame.width, frame.height | (rotation << 30), (uint32_t)(frame.stride / 4), (uint32_t)(scanout_.stride / 4)};\n"
    "        [encoder setComputePipelineState:opaque_];\n"
    "        [encoder setBuffer:source offset:0 atIndex:0];\n"
    "        [encoder setBuffer:target_ offset:0 atIndex:1];\n"
    "        [encoder setBytes:params length:sizeof params atIndex:3];\n"
    "        [encoder dispatchThreadgroups:MTLSizeMake((frame.width + 15) / 16, (frame.height + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];\n"
    "        [encoder endEncoding];\n"
    "        [commands commit];\n"
    "        [commands waitUntilCompleted];\n"
    "        return commands.status == MTLCommandBufferStatusCompleted ? kOk : kGpuFailed;\n"
    "    }\n") + old)
ll = root / 'drivers/AdrenoMetal/shaders/scanout_convert.ll'
s = ll.read_text()
begin = s.index('define void @scanout_opaque(')
end = s.index('ret void\n}\n', begin) + len('ret void\n}\n')
ll.write_text(s[:begin] + '''define void @scanout_opaque(ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src, ptr addrspace(1) noundef "air-buffer-no-alias" %dst, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p, align 16
  %ph = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %hr = load i32, ptr addrspace(2) %ph, align 4
  %h = and i32 %hr, 1073741823
  %rot = lshr i32 %hr, 30
  %pss = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %ss = load i32, ptr addrspace(2) %pss, align 8
  %pds = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %ds = load i32, ptr addrspace(2) %pds, align 4
  %x = extractelement <2 x i32> %gid, i64 0
  %y = extractelement <2 x i32> %gid, i64 1
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %x64 = zext i32 %x to i64
  %y64 = zext i32 %y to i64
  %ss64 = zext i32 %ss to i64
  %srow = mul i64 %y64, %ss64
  %si = add i64 %srow, %x64
  %sp = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si
  %v = load i32, ptr addrspace(1) %sp, align 4
  %px = or i32 %v, -16777216
  ; rotation 0: (row y, column x); 1: (row x, column h-1-y); 3: (row w-1-x, column y)
  %r1 = icmp eq i32 %rot, 1
  %r3 = icmp eq i32 %rot, 3
  %h1 = add i32 %h, -1
  %ty = sub i32 %h1, %y
  %w1 = add i32 %w, -1
  %tx = sub i32 %w1, %x
  %row3 = select i1 %r3, i32 %tx, i32 %y
  %row = select i1 %r1, i32 %x, i32 %row3
  %col3 = select i1 %r3, i32 %y, i32 %x
  %col = select i1 %r1, i32 %ty, i32 %col3
  %ds64 = zext i32 %ds to i64
  %row64 = zext i32 %row to i64
  %col64 = zext i32 %col to i64
  %drow = mul i64 %row64, %ds64
  %di = add i64 %drow, %col64
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %di
  store i32 %px, ptr addrspace(1) %dp, align 4
  br label %done

done:
  ret void
}
''' + s[end:])
print('patched drivers/AdrenoMetal/shaders/scanout_convert.ll')
