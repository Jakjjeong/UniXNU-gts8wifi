// gts8 focus overrides (apply.py puts this before @implementation NBEncoder in NativeBridgeMetalFrontend.mm), with gpu-census=1 and
// gpu-census-focus=<text>:
// gpu-focus-tex=<slot>:<mode> (NATIVE_METAL_FOCUS_TEX): while a focus pipeline is bound, its fragment texture <slot> is replaced by
//   z  a 32x32 BGRA8 texture of zero (transparent black)   g  of 0.5 grey (128 in every channel)   w  of white
//   n  nothing (no texture: the null descriptor reads zero)  v  a view of the bound texture holding only its level 0 (no mips to read)
//   Other pipelines get the texture the caller bound back.
// gpu-focus-dump=1 (NATIVE_METAL_FOCUS_DUMP): each fragment texture of at most 64x64 BGRA8/RGBA8 texels bound in this process is read
//   back once (GB rows: size, format, usage, whether replaceRegion filled it and its bytes per row, the first texels, how many distinct
//   texels and a hash).
static thread_local CFTypeRef tGcReal[16];   // the textures the caller bound to the fragment slots, retained
static thread_local bool tGcRebinding,tGcOverriding;
static int focusSlot() {static const int slot=[]{const char *v=getenv("NATIVE_METAL_FOCUS_TEX");return v?atoi(v):-1;}();return slot;}
static char focusMode() {static const char mode=[]{const char *v=getenv("NATIVE_METAL_FOCUS_TEX");const char *c=v?strchr(v,':'):nullptr;return c?c[1]:'n';}();return mode;}
static bool focusDump() {static const bool on=getenv("NATIVE_METAL_FOCUS_DUMP")!=nullptr;return on;}
static std::unordered_map<const void *,uint64_t> gGcReplaced;   // texture handle -> bytes per row of its last replaceRegion
static std::set<const void *> gGcDumped;
static void censusNoteReplace(const void *handle,uint64_t row) {std::lock_guard<std::mutex> lock(gGcLock);if(gGcReplaced.size()<4096)gGcReplaced[handle]=row;}
static bool focusBound() {return tGcRender>=0 && (gGc[tGcRender].flags&kGcFocus);}
static NBTexture *focusConstant(char mode) {
 static NBTexture *made[3];
 const int which=mode=='z'?0:mode=='g'?1:2;
 static std::mutex lock;std::lock_guard<std::mutex> guard(lock);
 if(made[which])return made[which];
 NmbTextureDescriptor d={2,80,32,32,1,1,1,1,1,0,0,0,0,0,1};
 NmbTexture *handle=nmb_texture_new(gDevice,&d);
 if(!handle)return nil;
 std::vector<uint8_t> bytes(32*32*4,(uint8_t)(which==0?0:which==1?128:255));
 const uint64_t region[6]={0,0,0,32,32,1};
 (void)nmb_texture_replace(handle,region,0,0,bytes.data(),32*4,bytes.size(),bytes.size());
 NBTexture *t=[NBTexture new];t.handle=handle;nmb_texture_describe(handle,&d);t.descriptor=d;
 made[which]=t;
 return t;
}
static const void *kFocusViewKey=&kFocusViewKey;
static id<MTLTexture> focusReplacement(id<MTLTexture> real) {
 const char mode=focusMode();
 if(mode=='n')return nil;
 if(mode=='v') {
  if(!real || real.mipmapLevelCount<=1)return real;
  id view=objc_getAssociatedObject(real,kFocusViewKey);
  if(!view) {
   view=[real newTextureViewWithPixelFormat:real.pixelFormat textureType:real.textureType levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
   if(view)objc_setAssociatedObject(real,kFocusViewKey,view,OBJC_ASSOCIATION_RETAIN);
  }
  return view?:real;
 }
 return (id<MTLTexture>)focusConstant(mode);
}
// A small texture's texels, read back once (gpu-focus-dump=1).
static void focusDumpTexture(NBTexture *t) {
 const NmbTextureDescriptor d=t.descriptor;
 if(!t.handle || d.width>64 || d.height>64 || (d.format!=80 && d.format!=81 && d.format!=70 && d.format!=71) || d.samples>1)return;
 {std::lock_guard<std::mutex> lock(gGcLock);if(gGcDumped.size()>=12 || !gGcDumped.insert(t.handle).second)return;}
 const uint64_t w=d.width,h=std::max<uint64_t>(d.height,1);
 std::vector<uint32_t> texels(w*h);
 const uint64_t region[6]={0,0,0,w,h,1};
 const bool read=nmb_texture_get_bytes(t.handle,texels.data(),w*4,w*h*4,w*h*4,region,0,0);
 std::set<uint32_t> distinct(texels.begin(),texels.end());
 uint64_t hash=1469598103934665603ull;for(uint32_t v:texels)hash=(hash^v)*1099511628211ull;
 int64_t row=-1;
 {std::lock_guard<std::mutex> lock(gGcLock);auto it=gGcReplaced.find(t.handle);if(it!=gGcReplaced.end())row=(int64_t)it->second;}
 char text[160];
 snprintf(text,sizeof text,"GB %llux%llu f%llu u%llx s%llu R%lld %s %08x %08x %08x %08x d%zu h%08llx",(unsigned long long)w,(unsigned long long)h,
          (unsigned long long)d.format,(unsigned long long)d.usage,(unsigned long long)((d.options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift),
          (long long)row,read?"ok":"RBFAIL",texels[0],texels[std::min<uint64_t>(1,w*h-1)],texels[std::min<uint64_t>(w+1,w*h-1)],
          texels[w*h/2+w/2<w*h?w*h/2+w/2:0],distinct.size(),(unsigned long long)(hash&0xffffffffull));
 std::lock_guard<std::mutex> lock(gGcLock);
 gGcDumpRows.push_back(text);
}
// A fragment texture bound: kept as the caller's, dumped where asked, and replaced while a focus pipeline is bound.
static id<MTLTexture> focusTexture(NSUInteger index,id<MTLTexture> texture) {
 if(tGcRebinding || index>=16)return texture;
 if(tGcReal[index])CFRelease(tGcReal[index]);
 tGcReal[index]=texture?CFBridgingRetain(texture):nullptr;
 if(texture && focusDump())focusDumpTexture((NBTexture *)texture);
 if((int)index==focusSlot() && focusBound()){tGcOverriding=true;return focusReplacement(texture);}
 return texture;
}
