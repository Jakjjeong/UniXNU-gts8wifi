// gts8 census and poison (scripts/gpu-patches/apply.py puts this before noteProblem in NativeBridgeMetalFrontend.mm).
//
// gpu-census=1 (NATIVE_METAL_CENSUS): every render and compute pipeline this process makes, keyed by its function, colour 0 format,
// sample count and what the frontend did to make it (XRFLAT, the no-fragment fallback), with its binds and draws (dispatches, largest
// threadgroup and threadgroup memory for a kernel); and every texture made, by where (device, automatic heap, placement heap). The render
// server sends it as the first rows of its telemetry table (the kernel's gts8-metal: row lines), the busiest entries first after the
// rescued ones.
// gpu-census-skip=<text> (NATIVE_METAL_CENSUS_SKIP): draws of a pipeline whose fragment (or vertex) function name holds <text>, and
// dispatches of a kernel whose name holds it, are left out, so one run shows which pipeline puts a block on the screen.
// gpu-census-focus=<text> (NATIVE_METAL_CENSUS_FOCUS): for draws of a pipeline whose fragment function name holds <text>, each distinct
// fragment texture and sampler bound (GT rows: the pipeline, the pass's target size, the slot, the texture's size, levels, format, view
// base level and kind, the sampler's filters, normalisation, addressing and LOD clamps).
// gpu-poison=N (NATIVE_METAL_POISON), each new texture filled once it is made:
//   1  magenta into textures of the device and of automatic heaps (the runtime zeroes the device's; a heap's start as its memory was);
//   2  zero (transparent black) into automatic heaps' textures alone: Metal does not zero them; the candidate fix if 1 shows magenta;
//   3  magenta into automatic heaps' textures alone.
// Never a placement heap's texture (it aliases what the caller put there), a multisample, memoryless, compressed, depth or stencil one,
// or one over a buffer or surface.
static bool censusOn() {static const bool on=getenv("NATIVE_METAL_CENSUS")!=nullptr;return on;}
static unsigned poisonMode() {static const unsigned mode=[]{const char *v=getenv("NATIVE_METAL_POISON");return v?(unsigned)atoi(v):0u;}();return mode;}
static const char *censusFocus() {static const char *focus=[]{const char *v=getenv("NATIVE_METAL_CENSUS_FOCUS");return v && *v?strdup(v):(char *)nullptr;}();return focus;}
static const char *censusSkip() {static const char *skip=[]{const char *v=getenv("NATIVE_METAL_CENSUS_SKIP");return v && *v?strdup(v):(char *)nullptr;}();return skip;}
enum : uint32_t {kGcBlend=1,kGcXrflat=2,kGcNofrag=4,kGcMsaa=8,kGcMulti=16,kGcSkip=32,kGcNoFragment=64,kGcFocus=128};
struct GcEntry {
 char kind;   // 'R' render, 'K' compute
 char name[48];
 uint32_t format,samples,flags,width;
 std::atomic<uint64_t> pipelines{0},binds{0},work{0};
 std::atomic<uint32_t> group{0},memory{0};
};
static GcEntry gGc[384];
static std::atomic<unsigned> gGcCount{0};
static std::mutex gGcLock;
static std::unordered_map<const void *,unsigned> gGcByHandle;
static std::atomic<uint64_t> gGcRender,gGcCompute,gGcXrflat,gGcNofrag,gGcMsaa,gGcTex[3],gGcPoisoned,gGcPoisonFailed,gGcPoisonSkipped,gGcSkipped;
static thread_local int tGcRender=-1,tGcCompute=-1;
static unsigned censusEntry(char kind,NSString *name,uint32_t format,uint32_t samples,uint32_t flags,uint32_t width) {
 char text[48];strlcpy(text,name.length?name.UTF8String:"-",sizeof text);
 const unsigned count=std::min<unsigned>(gGcCount.load(),384);
 for(unsigned i=0;i<count;i++) {
  GcEntry &e=gGc[i];
  if(e.kind==kind && e.format==format && e.samples==samples && e.flags==flags && !strcmp(e.name,text))return i;
 }
 if(count>=384)return 383;   // the last entry gathers the rest
 GcEntry &e=gGc[count];
 e.kind=kind;strlcpy(e.name,count==383?"(others)":text,sizeof e.name);e.format=format;e.samples=samples;e.flags=flags;e.width=width;
 gGcCount.store(count+1);
 return count;
}
static void censusRender(const void *handle,MTLRenderPipelineDescriptor *d,uint32_t rescued) {
 uint32_t flags=rescued;
 if(d.colorAttachments[0].blendingEnabled)flags|=kGcBlend;
 if(d.rasterSampleCount>1){flags|=kGcMsaa;gGcMsaa++;}
 if(!d.fragmentFunction)flags|=kGcNoFragment;
 unsigned colours=0;
 for(unsigned i=0;i<8;i++)if(d.colorAttachments[i].pixelFormat!=MTLPixelFormatInvalid)colours++;
 if(colours>1)flags|=kGcMulti;
 if(const char *skip=censusSkip())
  if((d.fragmentFunction.name && strstr(d.fragmentFunction.name.UTF8String,skip)) || (d.vertexFunction.name && strstr(d.vertexFunction.name.UTF8String,skip)))
   flags|=kGcSkip;
 if(const char *focus=censusFocus())
  if(d.fragmentFunction.name && strstr(d.fragmentFunction.name.UTF8String,focus))flags|=kGcFocus;
 if(rescued&kGcXrflat)gGcXrflat++;
 if(rescued&kGcNofrag)gGcNofrag++;
 gGcRender++;
 std::lock_guard<std::mutex> lock(gGcLock);
 NSString *name=d.fragmentFunction.name?:[@"v:" stringByAppendingString:d.vertexFunction.name?:@"-"];
 const unsigned at=censusEntry('R',name,(uint32_t)d.colorAttachments[0].pixelFormat,(uint32_t)d.rasterSampleCount,flags,0);
 gGc[at].pipelines++;
 gGcByHandle[handle]=at;
}
static void censusCompute(const void *handle,NSString *name,uint32_t width) {
 gGcCompute++;
 const uint32_t flags=(censusSkip() && name && strstr(name.UTF8String?:"",censusSkip()))?kGcSkip:0;
 std::lock_guard<std::mutex> lock(gGcLock);
 const unsigned at=censusEntry('K',name,0,0,flags,width);
 gGc[at].pipelines++;
 gGcByHandle[handle]=at;
}
static void censusForget(const void *handle) {
 if(!censusOn())return;
 std::lock_guard<std::mutex> lock(gGcLock);
 gGcByHandle.erase(handle);
}
static void censusBind(const void *handle,bool compute) {
 int at=-1;
 {std::lock_guard<std::mutex> lock(gGcLock);auto it=gGcByHandle.find(handle);if(it!=gGcByHandle.end())at=(int)it->second;}
 (compute?tGcCompute:tGcRender)=at;
 if(at>=0)gGc[at].binds++;
}
// The fragment textures and samplers bound on this thread (gpu-census-focus=), as values: a binding outlives nothing it names.
struct GcTexSnap {bool bound;uint32_t w,h,levels,format,type,base,kind,usage;};
struct GcSmpSnap {bool bound;uint32_t min,mag,mip,normalized,s,t;float lodMin,lodMax;};
static thread_local GcTexSnap tGcTex[16];
static thread_local GcSmpSnap tGcSmp[16];
static std::set<std::string> gGcFocusRows;
static std::vector<std::string> gGcDumpRows;   // gpu-focus-dump=1 (gts8-focus.mm.inc)
static std::unordered_map<const void *,uint64_t> gGcReplaced;   // texture handle -> bytes per row of its last replaceRegion
static void censusNoteReplace(const void *handle,uint64_t row) {std::lock_guard<std::mutex> lock(gGcLock);if(gGcReplaced.size()<4096)gGcReplaced[handle]=row;}
static void censusBindTexture(unsigned slot,bool bound,const NmbTextureDescriptor &d,unsigned base,unsigned kind) {
 if(slot>=16)return;
 tGcTex[slot]={bound,(uint32_t)d.width,(uint32_t)d.height,(uint32_t)d.levels,(uint32_t)d.format,(uint32_t)d.type,base,kind,(uint32_t)d.usage};
}
static void censusBindSampler(unsigned slot,bool bound,const NmbSamplerDescriptor &d) {
 if(slot>=16)return;
 tGcSmp[slot]={bound,(uint32_t)d.min_filter,(uint32_t)d.mag_filter,(uint32_t)d.mip_filter,(uint32_t)d.normalized,(uint32_t)d.s_address,
               (uint32_t)d.t_address,d.lod_min,d.lod_max};
}
static void censusFocusDraw(const GcEntry &e,uint32_t targetW,uint32_t targetH) {
 for(unsigned slot=0;slot<16;slot++) {
  const GcTexSnap &t=tGcTex[slot];const GcSmpSnap &m=tGcSmp[slot];
  if(!t.bound && !m.bound)continue;
  char text[160];int n=snprintf(text,sizeof text,"GT %.16s %ux%u %u:",e.name,targetW,targetH,slot);
  // kind: v a view, s over a surface, b over a buffer, h in a heap
  if(t.bound)n+=snprintf(text+n,sizeof text-n," %ux%u L%u b%u f%u t%u u%x %s%s%s%s",t.w,t.h,t.levels,t.base,t.format,t.type,t.usage,
                         (t.kind&1)?"v":"",(t.kind&2)?"s":"",(t.kind&4)?"b":"",(t.kind&8)?"h":"");
  if(m.bound && n>0 && n<(int)sizeof text)snprintf(text+n,sizeof text-n," |m%u%u%u n%u a%u%u l%g-%g",m.min,m.mag,m.mip,m.normalized,m.s,m.t,m.lodMin,m.lodMax);
  std::lock_guard<std::mutex> lock(gGcLock);
  if(gGcFocusRows.size()<24)gGcFocusRows.insert(text);
 }
}
// A draw of the bound render pipeline: true where gpu-census-skip= names it (the draw is left out).
static bool censusDraw(uint32_t targetW=0,uint32_t targetH=0) {
 if(tGcRender<0)return false;
 GcEntry &e=gGc[tGcRender];
 e.work++;
 if(e.flags&kGcFocus)censusFocusDraw(e,targetW,targetH);
 if(e.flags&kGcSkip){gGcSkipped++;return true;}
 return false;
}
// A dispatch of the bound kernel (threads: its threadgroup's, 0 for an indirect one): true where gpu-census-skip= names it.
static bool censusDispatch(uint64_t threads) {
 if(tGcCompute<0)return false;
 GcEntry &e=gGc[tGcCompute];
 e.work++;
 uint32_t seen=e.group.load();
 while(threads>seen && !e.group.compare_exchange_weak(seen,(uint32_t)threads)) {}
 if(e.flags&kGcSkip){gGcSkipped++;return true;}
 return false;
}
static void censusThreadgroupMemory(uint64_t length) {
 if(tGcCompute<0)return;
 GcEntry &e=gGc[tGcCompute];
 uint32_t seen=e.memory.load();
 while(length>seen && !e.memory.compare_exchange_weak(seen,(uint32_t)length)) {}
}
// One texel of the poison: magenta (red 1, green 0, blue 1, alpha 1) or zero, in `format`'s bytes; its size, 0 for a format left alone.
static unsigned poisonTexel(uint64_t format,bool magenta,uint8_t out[16]) {
 memset(out,0,16);
 auto put=[&](std::initializer_list<uint8_t> bytes){unsigned n=0;for(uint8_t b:bytes)out[n++]=magenta?b:0;return n;};
 switch(format) {
  case 1:case 10:case 11:return put({0xff});                                         // A8, R8
  case 20:return put({0xff,0xff});                                                   // R16Unorm
  case 25:return put({0x00,0x3c});                                                   // R16Float
  case 30:case 31:return put({0xff,0x00});                                           // RG8
  case 55:return put({0,0,0x80,0x3f});                                               // R32Float
  case 60:return put({0xff,0xff,0,0});                                               // RG16Unorm
  case 65:return put({0x00,0x3c,0,0});                                               // RG16Float
  case 70:case 71:case 80:case 81:return put({0xff,0x00,0xff,0xff});                 // RGBA8, BGRA8
  case 90:case 94:return put({0xff,0x03,0xf0,0xff});                                 // RGB10A2, BGR10A2
  case 105:return put({0,0,0x80,0x3f,0,0,0,0});                                      // RG32Float
  case 110:return put({0xff,0xff,0,0,0xff,0xff,0xff,0xff});                          // RGBA16Unorm
  case 115:return put({0x00,0x3c,0,0,0x00,0x3c,0x00,0x3c});                          // RGBA16Float
  case 125:return put({0,0,0x80,0x3f,0,0,0,0,0,0,0x80,0x3f,0,0,0x80,0x3f});          // RGBA32Float
  // Extended range: code 384 is 0.0 and 894 is 1.0, in zero mode every channel 0.0.
  case 554:case 555:
   if(magenta){const uint8_t b[4]={0x7e,0x03,0xe6,0x37};memcpy(out,b,4);}
   else {const uint8_t b[4]={0x80,0x01,0x06,0x18};memcpy(out,b,4);}
   return 4;
  case 552:case 553:
   if(magenta){const uint8_t b[8]={0x80,0xdf,0x00,0x60,0x80,0xdf,0x80,0xdf};memcpy(out,b,8);}
   else {const uint8_t b[8]={0x00,0x60,0x00,0x60,0x00,0x60,0x00,0x60};memcpy(out,b,8);}
   return 8;
  default:return 0;
 }
}
// A texture just made: counted by where (0 the device, 1 an automatic heap, 2 a placement heap) and poisoned as gpu-poison= says.
static void censusTexture(NmbTexture *handle,const NmbTextureDescriptor &d,unsigned where) {
 gGcTex[std::min(where,2u)]++;
 const unsigned mode=poisonMode();
 if(!mode || !handle || where==2)return;
 if(where==0 && mode!=1)return;
 const bool magenta=mode!=2;
 uint8_t texel[16];
 const unsigned size=poisonTexel(d.format,magenta,texel);
 const uint64_t storage=(d.options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift;
 const bool shaped=d.type==MTLTextureType1D || d.type==MTLTextureType1DArray || d.type==MTLTextureType2D || d.type==MTLTextureType2DArray ||
                   d.type==MTLTextureTypeCube || d.type==MTLTextureTypeCubeArray;
 if(!size || d.samples>1 || storage==MTLStorageModeMemoryless || !shaped || !d.width || d.width*(uint64_t)std::max<uint64_t>(d.height,1)*size>(64u<<20)){gGcPoisonSkipped++;return;}
 const uint64_t faces=(d.type==MTLTextureTypeCube || d.type==MTLTextureTypeCubeArray)?6:1;
 const uint64_t slices=faces*std::max<uint64_t>(d.array_length,1);
 std::vector<uint8_t> bytes;
 bool ok=true;
 for(uint64_t level=0;level<std::max<uint64_t>(d.levels,1);level++) {
  const uint64_t w=std::max<uint64_t>(d.width>>level,1),h=std::max<uint64_t>(std::max<uint64_t>(d.height,1)>>level,1);
  const uint64_t row=w*size,image=row*h;
  if(bytes.size()<image) {
   const size_t had=bytes.size();bytes.resize(image);
   for(size_t at=had-had%size;at+size<=image;at+=size)memcpy(bytes.data()+at,texel,size);
  }
  for(uint64_t slice=0;slice<slices;slice++) {
   const uint64_t region[6]={0,0,0,w,h,1};
   if(!nmb_texture_replace(handle,region,level,slice,bytes.data(),row,image,image))ok=false;
  }
 }
 if(ok)gGcPoisoned++;else gGcPoisonFailed++;
}
// The census as telemetry rows: the totals, then the rescued and skipped pipelines, the kernels and the rest, busiest first.
static void censusTable(const std::function<void(const char *)> &emit) {
 char text[128];
 snprintf(text,sizeof text,"GC r%llu k%llu X%llu N%llu M%llu tex%llu/%llu/%llu P%u ok%llu f%llu s%llu sk%llu",
  (unsigned long long)gGcRender.load(),(unsigned long long)gGcCompute.load(),(unsigned long long)gGcXrflat.load(),
  (unsigned long long)gGcNofrag.load(),(unsigned long long)gGcMsaa.load(),(unsigned long long)gGcTex[0].load(),
  (unsigned long long)gGcTex[1].load(),(unsigned long long)gGcTex[2].load(),poisonMode(),(unsigned long long)gGcPoisoned.load(),
  (unsigned long long)gGcPoisonFailed.load(),(unsigned long long)gGcPoisonSkipped.load(),(unsigned long long)gGcSkipped.load());
 emit(text);
 for(const std::string &row:gGcFocusRows)emit(row.c_str());
 for(const std::string &row:gGcDumpRows)emit(row.c_str());
 const unsigned count=std::min<unsigned>(gGcCount.load(),384);
 std::vector<unsigned> order(count);
 for(unsigned i=0;i<count;i++)order[i]=i;
 auto rank=[](const GcEntry &e){return (e.flags&(kGcXrflat|kGcNofrag|kGcSkip))?0:e.kind=='K'?1:2;};
 std::stable_sort(order.begin(),order.end(),[&](unsigned a,unsigned b){
  const int ra=rank(gGc[a]),rb=rank(gGc[b]);
  if(ra!=rb)return ra<rb;
  return gGc[a].work.load()>gGc[b].work.load();
 });
 for(unsigned i=0;i<count && i+gGcFocusRows.size()+gGcDumpRows.size()<44;i++) {
  const GcEntry &e=gGc[order[i]];
  if(e.kind=='K')
   snprintf(text,sizeof text,"GK %.40s%s w%u tg%u tm%u d%llu b%llu p%llu",e.name,(e.flags&kGcSkip)?" S":"",e.width,e.group.load(),e.memory.load(),
            (unsigned long long)e.work.load(),(unsigned long long)e.binds.load(),(unsigned long long)e.pipelines.load());
  else {
   char flags[8]={};unsigned n=0;
   if(e.flags&kGcBlend)flags[n++]='B';
   if(e.flags&kGcXrflat)flags[n++]='X';
   if(e.flags&kGcNofrag)flags[n++]='N';
   if(e.flags&kGcMsaa)flags[n++]='M';
   if(e.flags&kGcMulti)flags[n++]='A';
   if(e.flags&kGcSkip)flags[n++]='S';
   if(e.flags&kGcNoFragment)flags[n++]='V';
   if(e.flags&kGcFocus)flags[n++]='F';
   snprintf(text,sizeof text,"GR %.40s f%u s%u %s d%llu b%llu p%llu",e.name,e.format,e.samples,n?flags:"-",
            (unsigned long long)e.work.load(),(unsigned long long)e.binds.load(),(unsigned long long)e.pipelines.load());
  }
  emit(text);
 }
}
