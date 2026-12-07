#!/usr/bin/env python3
"""The Tab S8's changes to UniXNU's Turnip and Adreno Metal plugin build, from tabs8-dataseed's gpu-addon.yml (iPadOS 17):

  apply.py UNIXNU

Turnip linked with chained fixups (scripts/macho-self-bind-weak-imports.py refuses an image without LC_DYLD_CHAINED_FIXUPS); the
plugin's problem hook in the render server too; a refused render pipeline made again unblended on an extended-range attachment
(XRFLAT) or without its fragment function (FB); and metal2vulkan's extended-range color fetch (0015-*.patch beside this script),
recorded after UniXNU's own translator patches; the glass-noise instrumentation (gts8-census.mm.inc beside this script): gpu-census=1
(every pipeline by function, format and rescue, its binds and draws, as the render server's first telemetry rows), gpu-census-skip=<text>
(that pipeline's draws left out), gpu-poison=N (new textures filled: 1 magenta, 2 zero into automatic heaps' textures, 3 magenta into
those alone), m2v-safe=1 (every runtime optimisation with a kill switch off) and tu-linear=N (Turnip's colour images linear instead of tiled,
turnip-gts8-linear-switch.patch); m2v-emu-simd=1 (metal2vulkan's emulated 32-lane simdgroups for every kernel, 0016-*.patch beside
this script); gpu-census-focus=<text> (the textures and samplers a pipeline's draws bind, GT rows); ir3-nofp16=1; ir3-debug=<flags> (IR3_SHADER_DEBUG); ir3 without alias.tex/alias.rt (ir3-gts8-no-alias.patch, ir3-alias=tex|rt|all to
re-enable); gpu-focus-tex=<slot>:<z|g|w|n|v> and gpu-focus-dump=1 (gts8-focus.mm.inc beside this script)."""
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
    " NSString *firstWhy=handle?nil:lastError();uint32_t gcRescued=0;\n"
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
    "   if(handle){noteProblem([NSString stringWithFormat:@\"XRFLAT %@\",d.fragmentFunction.name]);gcRescued|=kGcXrflat;}\n"
    "  }\n"
    " }\n"
    " if(!handle && d.fragmentFunction) {\n"
    "  NSString *why=firstWhy?:lastError();\n"
    "  MTLRenderPipelineDescriptor *bare=[d copy];bare.fragmentFunction=nil;\n"
    "  auto *q=new NBRenderDescriptor();NSError *bareError=nil;\n"
    "  if(renderDescriptor(bare,q,&bareError))handle=nmb_render_pipeline_new_with_options(gDevice,q,&creation);\n"
    "  delete q;if(handle)gcRescued|=kGcNofrag;\n"
    "  NSMutableString *formats=[NSMutableString string];\n"
    "  for(unsigned i=0;i<8;i++){MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];if(a.pixelFormat!=MTLPixelFormatInvalid)[formats appendFormat:@\"c%u=%lu%@ \",i,(unsigned long)a.pixelFormat,a.blendingEnabled?@\"b\":@\"\"];}\n"
    "  NSRange at=[why rangeOfString:@\"location:\"];\n"
    "  NSString *tail=at.location==NSNotFound?why:[why substringFromIndex:at.location+9];\n"
    "  tail=[tail stringByReplacingOccurrencesOfString:@\"Metadata { \" withString:@\"\"];\n"
    "  noteProblem([NSString stringWithFormat:@\"FB%d %@ %@| %@\",handle?1:0,d.fragmentFunction.name,formats,tail]);\n"
    " }\n"))

# The census and poison (gts8-census.mm.inc beside this script: gpu-census=1, gpu-census-skip=, gpu-poison=N) and m2v-safe=1.
frontend = 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm'
old = "static void noteProblem(NSString *what) {\n"
replace(frontend, old, (here / 'gts8-census.mm.inc').read_text() + old)
old = " if(dumpRange().first)state.dumpInfo=renderDumpInfo(d);\n"
replace(frontend, old, old + " if(censusOn())censusRender(handle,d,gcRescued);\n")
old = " NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;gPipelines++;"
replace(frontend, old, " if(censusOn())censusCompute(handle,function.name,(uint32_t)nmb_compute_pipeline_execution_width(handle));\n" + old)
old = " NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;state.label=d.label;gPipelines++;"
replace(frontend, old, " if(censusOn())censusCompute(handle,d.computeFunction.name,(uint32_t)nmb_compute_pipeline_execution_width(handle));\n" + old)
replace(frontend, "nmb_render_pipeline_release(_handle);}", "censusForget(_handle);nmb_render_pipeline_release(_handle);}")
replace(frontend, "nmb_compute_pipeline_release(_handle);}", "censusForget(_handle);nmb_compute_pipeline_release(_handle);}")
old = 'if(![(id)state isKindOfClass:[NBRenderPipeline class]]){[self.commandBuffer refuse:@"foreign render pipeline"];return;}\n'
replace(frontend, old, old + " if(censusOn())censusBind(((NBRenderPipeline *)state).handle,false);\n" + (
    " if(censusOn() && focusSlot()>=0 && focusSlot()<16) {\n"
    "  const int fs=focusSlot();\n"
    "  if(focusBound()){id<MTLTexture> real=(__bridge id<MTLTexture>)tGcReal[fs];tGcRebinding=true;[self texture:focusReplacement(real) index:(NSUInteger)fs stage:2];tGcRebinding=false;tGcOverriding=true;}\n"
    "  else if(tGcOverriding){tGcRebinding=true;[self texture:(__bridge id<MTLTexture>)tGcReal[fs] index:(NSUInteger)fs stage:2];tGcRebinding=false;tGcOverriding=false;}\n"
    " }\n"))
old = "@implementation NBEncoder\n"
replace(frontend, old, (here / 'gts8-focus.mm.inc').read_text() + old)
old = "- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {\n"
replace(frontend, old, old + " if(censusOn())censusNoteReplace(_handle,row);\n")
old = 'if(![(id)state isKindOfClass:[NBComputePipeline class]]){[self.commandBuffer refuse:@"foreign compute pipeline"];return;}\n'
replace(frontend, old, old + " if(censusOn())censusBind(((NBComputePipeline *)state).handle,true);\n")
old = "- (BOOL)skipDraw {\n"
replace(frontend, old, old + " if(censusOn() && censusDraw(_targetW,_targetH))return YES;\n")
old = 'if(texture && ![(id)texture isKindOfClass:[NBTexture class]]){[_commandBuffer refuse:@"foreign texture"];return;}\n'
replace(frontend, old, old + (
    " if(censusOn() && stage==2)texture=focusTexture(index,texture);\n"
    " if(censusOn() && stage==2 && index<16) {\n"
    "  NBTexture *ct=(NBTexture *)texture;NmbTextureDescriptor cd={};if(ct)cd=ct.descriptor;\n"
    "  censusBindTexture((unsigned)index,ct!=nil,cd,ct?(unsigned)ct.parentRelativeLevel:0u,\n"
    "                    ct?((ct.parent?1u:0u)|(ct.surface?2u:0u)|(ct.buffer?4u:0u)|(ct.parentHeap?8u:0u)):0u);\n"
    " }\n"))
old = 'if(sampler && ![(id)sampler isKindOfClass:[NBSampler class]]){[_commandBuffer refuse:@"foreign sampler"];return;}\n if(sampler)[_commandBuffer own:sampler];\n'
replace(frontend, old, old + " if(censusOn() && stage==2 && index<16){NmbSamplerDescriptor sd={};if(sampler)sd=((NBSampler *)sampler).descriptor;censusBindSampler((unsigned)index,sampler!=nil,sd);}\n")
old = "- (void)dispatch:(MTLSize)size group:(MTLSize)group threads:(bool)threads {\n"
replace(frontend, old, old + " if(censusOn() && censusDispatch((uint64_t)group.width*group.height*group.depth))return;\n")
old = " [self.commandBuffer own:buffer];\n gDispatches++;self.commandBuffer->encodedWork.dispatches++;"
replace(frontend, old, " [self.commandBuffer own:buffer];\n if(censusOn() && censusDispatch(0))return;\n" + old[len(" [self.commandBuffer own:buffer];\n"):])
old = "- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i {\n"
replace(frontend, old, old + " if(censusOn())censusThreadgroupMemory(n);\n")
old = " if(isPvrtc(d.pixelFormat))texture.pvrtc=(uint32_t)d.pixelFormat;\n return (id<MTLTexture>)texture;"
replace(frontend, old, " if(poisonMode() || censusOn())censusTexture(handle,descriptor,0);\n" + old)
old = " texture.parentHeap=(id<MTLHeap>)self;texture.heapOffset=offset==UINT64_MAX?0:offset;return (id<MTLTexture>)texture;"
replace(frontend, old, " if(poisonMode() || censusOn())censusTexture(handle,descriptor,offset==UINT64_MAX?1:2);\n" + old)
old = " using ull=unsigned long long;\n // Turnip's own counters"
replace(frontend, old, " if(censusOn()){std::lock_guard<std::mutex> lock(gGcLock);censusTable([&](const char *t){row(\"%s\",t);});}\n" + old)
plugin = 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm'
# Turnip's TU_GTS8_LINEAR (turnip-gts8-linear-switch.patch beside this script, recorded last in the Mesa patch list): tu-linear=N lays
# colour images out linearly (1 all, 2 mutable-format ones, 4 copy destinations that are not render targets, 8 render targets).
import json
# ir3 without a7xx alias.tex and alias.rt (ir3-gts8-no-alias.patch: the glass_background_*_lph block speckle, v61/v62); ir3-alias=tex,
# rt or all brings them back.
inputs = root / 'scripts/data/adreno-compiler-inputs.json'
pins = json.loads(inputs.read_text())
for name in ('turnip-gts8-linear-switch.patch', 'ir3-gts8-no-alias.patch'):
    shutil.copy(here / name, root / 'patches/mesa/')
    pins['patches'].append('patches/mesa/' + name)
inputs.write_text(json.dumps(pins, indent=2) + '\n')
print('patched scripts/data/adreno-compiler-inputs.json')
old = '        if (bootArgSet("metal-tile=1")) setenv("NATIVE_METAL_TILE", "1", 1); else unsetenv("NATIVE_METAL_TILE");\n'
replace(plugin, old, old + (
    "        // gts8: gpu-census=1, gpu-census-skip=<text> and gpu-poison=N (scripts/gpu-patches/gts8-census.mm.inc).\n"
    "        if (bootArgSet(\"gpu-census=1\")) setenv(\"NATIVE_METAL_CENSUS\", \"1\", 1); else unsetenv(\"NATIVE_METAL_CENSUS\");\n"
    "        {char v[48] = {}; if (bootArgValue(\"gpu-census-skip=\", v, sizeof v) && v[0]) setenv(\"NATIVE_METAL_CENSUS_SKIP\", v, 1); else unsetenv(\"NATIVE_METAL_CENSUS_SKIP\");}\n"
    "        {char v[16] = {}; if (bootArgValue(\"gpu-poison=\", v, sizeof v) && v[0]) setenv(\"NATIVE_METAL_POISON\", v, 1); else unsetenv(\"NATIVE_METAL_POISON\");}\n"
    "        {char v[16] = {}; if (bootArgValue(\"tu-linear=\", v, sizeof v) && v[0]) setenv(\"TU_GTS8_LINEAR\", v, 1); else unsetenv(\"TU_GTS8_LINEAR\");}\n"
    "        {char v[48] = {}; if (bootArgValue(\"gpu-census-focus=\", v, sizeof v) && v[0]) setenv(\"NATIVE_METAL_CENSUS_FOCUS\", v, 1); else unsetenv(\"NATIVE_METAL_CENSUS_FOCUS\");}\n"
    "        {char v[16] = {}; if (bootArgValue(\"gpu-focus-tex=\", v, sizeof v) && v[0]) setenv(\"NATIVE_METAL_FOCUS_TEX\", v, 1); else unsetenv(\"NATIVE_METAL_FOCUS_TEX\");}\n"
    "        if (bootArgSet(\"gpu-focus-dump=1\")) setenv(\"NATIVE_METAL_FOCUS_DUMP\", \"1\", 1); else unsetenv(\"NATIVE_METAL_FOCUS_DUMP\");\n"
    "        // ir3-nofp16=1: ir3 without its fp16 lowering of mediump fragment inputs and 16-bit ALU optimisation (IR3_SHADER_DEBUG=nofp16;\n"
    "        // part of Turnip's pipeline cache key, so cached programs are rebuilt).\n"
    "        if (bootArgSet(\"ir3-nofp16=1\")) setenv(\"IR3_SHADER_DEBUG\", \"nofp16\", 1);\n"
    "        // ir3-debug=<flags>: IR3_SHADER_DEBUG for every Metal process, e.g. fullsync,noaliastex,nodescprefetch (the codegen flags are\n"
    "        // in ir3's hash key, so cached programs are rebuilt); it takes the place of ir3-nofp16=1.\n"
    "        {char v[160] = {}; if (bootArgValue(\"ir3-debug=\", v, sizeof v) && v[0]) setenv(\"IR3_SHADER_DEBUG\", v, 1);}\n"
    "        // ir3-alias=tex|rt|all: ir3's a7xx alias.tex / alias.rt back on (ir3-gts8-no-alias.patch turns both off).\n"
    "        {char v[16] = {}; if (bootArgValue(\"ir3-alias=\", v, sizeof v) && v[0]) setenv(\"IR3_GTS8_ALIAS\", v, 1); else unsetenv(\"IR3_GTS8_ALIAS\");}\n"
    "        // m2v-emu-simd=1: every kernel with SIMD-group operations runs metal2vulkan's emulated simdgroups (0016-*.patch).\n"
    "        if (bootArgSet(\"m2v-emu-simd=1\")) setenv(\"METAL2VULKAN_FORCE_EMULATED_SIMD\", \"1\", 1); else unsetenv(\"METAL2VULKAN_FORCE_EMULATED_SIMD\");\n"
    "        // gts8 m2v-safe=1: every runtime optimisation with a kill switch off at once (pass fusion, in-pass feedback barriers, dynamic\n"
    "        // feedback loops, state dedup, DONT_CARE stores, Over upload/readback skips, inline encoding, lazy staging, reserve trim, the\n"
    "        // profiled autotuner); a change with it is then bisected with the single switches.\n"
    "        if (bootArgSet(\"m2v-safe=1\")) {\n"
    "            setenv(\"METAL2VULKAN_DYN_FEEDBACK_LOOP\", \"0\", 1); setenv(\"METAL2VULKAN_FE_DEDUP\", \"0\", 1);\n"
    "            unsetenv(\"METAL2VULKAN_PASS_FUSION\"); unsetenv(\"METAL2VULKAN_FB_INPASS\");\n"
    "            setenv(\"METAL2VULKAN_DONTCARE_STORE\", \"0\", 1); setenv(\"METAL2VULKAN_OVER_DIRECTIONAL\", \"0\", 1);\n"
    "            setenv(\"METAL2VULKAN_OVER_SEED_SKIP\", \"0\", 1); unsetenv(\"METAL2VULKAN_INLINE_ENCODE\");\n"
    "            unsetenv(\"METAL2VULKAN_LAZY_STAGING\"); unsetenv(\"METAL2VULKAN_TRIM_RESERVES\"); unsetenv(\"TU_AUTOTUNE_ALGO\");\n"
    "        }\n"))
old = '        if (getenv("SHENG_DIAG")) {\n            pthread_t telemetry;'
replace(plugin, old, old.replace('getenv("SHENG_DIAG")', 'getenv("SHENG_DIAG") || getenv("NATIVE_METAL_CENSUS")'))

old = "    '0014-runtime-m65-compact-descriptor-pool-and-slabs.patch',\n"
replace('scripts/build-adreno-metal-bridge.py', old, old + "    '0015-gts8-extended-range-color-fetch.patch',\n"
        "    '0016-gts8-force-emulated-simdgroups.patch',\n")
for name in ('0015-gts8-extended-range-color-fetch.patch', '0016-gts8-force-emulated-simdgroups.patch'):
    shutil.copy(here / name, root / 'drivers/AdrenoMetal/bridge/patches/')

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

# supportsFamily: looked up its caller with dladdr on every call (to answer RenderBox differently). QuartzCore's pixel-format lookups ask it
# through Metal.framework, several times for each surface it makes, and dladdr walks that image's whole symbol table (28381 entries in
# 26C5035r's cache) for the nearest name: 26 of 98 on-CPU drawing samples of WindowServer's main thread (v110 to v153a) were in that walk.
# The answer for a return address never changes, so it is looked up once and kept. The existing A/B file (no-answer-cache) asks every time.
replace('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm',
        "static BOOL (*gFamilyAnswer)(id,SEL,NSUInteger);\n",
        "static BOOL (*gFamilyAnswer)(id,SEL,NSUInteger);\n"
        "// Whether a return address lies in RenderBox. Kept for each call site in one word: the address (4-byte aligned) with the answer in bit 0,\n"
        "// so a reader never sees the address of one site with the answer of another; two sites that share a slot only look up again.\n"
        "static bool siteInRenderBox(const void *address) {\n"
        " static std::atomic<uintptr_t> sites[512];\n"
        " const uintptr_t site=(uintptr_t)address;\n"
        " std::atomic<uintptr_t> &slot=sites[(site>>2)%512];\n"
        " const uintptr_t seen=slot.load(std::memory_order_relaxed);\n"
        " if(!gNoAnswerCache && (seen&~(uintptr_t)1)==site)return seen&1;\n"
        " Dl_info info;\n"
        " const bool inside=dladdr(address,&info) && info.dli_fname && strstr(info.dli_fname,\"/RenderBox.framework/\");\n"
        " slot.store(site|(inside?1:0),std::memory_order_relaxed);\n"
        " return inside;\n"
        "}\n")
replace('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm',
        "  Dl_info caller;\n"
        "  if(dladdr(__builtin_return_address(0),&caller) && caller.dli_fname && strstr(caller.dli_fname,\"/RenderBox.framework/\"))return NO;\n",
        "  if(siteInRenderBox(__builtin_return_address(0)))return NO;\n")
