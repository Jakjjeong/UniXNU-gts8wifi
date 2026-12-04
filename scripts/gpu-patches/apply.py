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
