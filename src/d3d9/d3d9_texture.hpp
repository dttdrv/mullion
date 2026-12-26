// a Direct3D 9 texture and the stage that samples it: the texture over a D3D11 texture, whose bytes are the CPU's
// while its pool lets the CPU write them (as a D3D9 buffer's are), the sampler its stage samples through, and the
// operation that stage performs on the texture. a level of a texture is a surface of its own, and a lock of one
// through the texture and through that surface is the same lock (IMTLD3D9LockTarget, d3d9_surface.hpp).
#pragma once
#include "d3d9_common.hpp"
#include "d3d9_surface.hpp"
#include <memory>
#include <variant>
#include <vector>

namespace mullion::d3d9 {

extern const IID IID_IMTLD3D9Texture;

// what the device asks a texture for: the view a draw samples it through, and whether its bytes are the CPU's (a
// managed texture's are, and a lock of one marks it for the upload its unlock does)
struct IMTLD3D9Texture {
  virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
  virtual ULONG STDMETHODCALLTYPE Release() = 0;
  // SetTexture holds a private reference so the bound texture's public count does not change (Wine's test_refcount)
  virtual void add_private_ref() = 0;
  virtual void release_private_ref() = 0;
  // the view a draw samples it through, as sRGB for D3DSAMP_SRGBTEXTURE where its format has an sRGB view
  virtual ID3D11ShaderResourceView *view(bool srgb = false) = 0;
  // whether a draw may render into it, and the view of a copy of it for the draw that samples it at the same time, which
  // D3D9 allows and D3D11 does not. `refresh` copies it again even if nothing said it was written
  virtual bool attachable() const { return false; }
  virtual ID3D11ShaderResourceView *copied_view([[maybe_unused]] bool srgb, [[maybe_unused]] bool refresh) {
    return nullptr;
  }
  // the D3D11 texture under it, which UpdateTexture's destination is written through and a target is made of
  virtual ID3D11Texture2D *texture() = 0;
  // a write reached the texture's pixels (UpdateTexture and UpdateSurface write through texture()): a luminance
  // texture's sampling twin is made again when it is next sampled
  virtual void sampling_changed() {}
  // whether levels below the game's one are made by the device, and a draw's making them again once that one was written
  virtual bool generates_levels() const { return false; }
  virtual void generate_levels() {}
  // a volume texture's D3D11 TEXTURE3D; 2D and cube textures have none
  virtual ID3D11Texture3D *volume() { return nullptr; }
  // the resource a fixed-function stage sampling this texture reads: D3DRTYPE_TEXTURE (2D), D3DRTYPE_CUBETEXTURE or
  // D3DRTYPE_VOLUMETEXTURE. a cube's coordinate is a direction and a volume's a point in its box, so the stage cannot
  // sample either through a 2D declaration
  virtual D3DRESOURCETYPE dimension() const = 0;
  // the Direct3D 9 format it was made in
  virtual D3DFORMAT d3d9_format() const = 0;
  virtual D3DPOOL pool() = 0;
  virtual bool managed() = 0;
  // the level SetLOD chose
  virtual DWORD most_detailed() const = 0;
  virtual const DirtyRegions &dirty_regions() const = 0;
  // UpdateTexture copied them
  virtual void clear_dirty_regions() = 0;
};

// what every texture class is: its public interface, then what the device asks of it
template <typename Interface> struct BaseTexture9 : Interface, IMTLD3D9Texture {
  static_assert(sizeof(Interface) == sizeof(IDirect3DBaseTexture9));
};

// without a call through the public vtbl: Wine's device.c replaces lpVtbl with 0xdeadbeef and still expects SetTexture
// to succeed (test_get_set_texture). the interfaces hold a vtbl pointer alone, so the cast fits all three classes
inline IMTLD3D9Texture *
texture_of(IDirect3DBaseTexture9 *texture) {
  return static_cast<BaseTexture9<IDirect3DTexture9> *>(static_cast<IDirect3DTexture9 *>(texture));
}

// offsets are into the CPU level, whose row and slice pitches stay the same for a partial upload.
struct TextureUpload {
  UINT level;
  D3D11_BOX box;
  size_t offset;
};
struct CpuTextureLock {};
using TextureLock = std::variant<std::monostate, CpuTextureLock, TextureUpload>;

// a face and mip lock independently, including through the level's surface.
class Texture9Storage {
public:
  // `dynamic` is a D3DUSAGE_DYNAMIC texture's storage: its levels are mapped for the application to write, with
  // D3DLOCK_DISCARD discarding the level's earlier contents and D3DLOCK_NOOVERWRITE promising not to overwrite pixels
  // the GPU may still read (Microsoft Learn, D3DLOCK_DISCARD, D3DLOCK_NOOVERWRITE)
  Texture9Storage(
      ComPtr<ID3D11Texture2D> texture, const ComPtr<ID3D11ShaderResourceView> &view,
      const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, UINT levels, D3DPOOL pool, bool lockable,
      bool can_generate_mips, bool dynamic = false
  );

  HRESULT lock(UINT level, const RECT *rect, D3DLOCKED_RECT *locked, DWORD flags);
  HRESULT unlock_level(UINT level);
  // CPU shadow of a level without taking a lock: UpdateTexture may copy while a LockRect is held (Wine device.c).
  HRESULT peek_level(UINT level, D3DLOCKED_RECT *locked) const;
  // the same texture on the device a Reset makes: the description it was made with, and the levels whose bytes are the
  // CPU's put back onto it, which is how a managed texture keeps what the game authored across a device reset
  // (IDirect3DDevice9::Reset: "D3DPOOL_MANAGED resources ... are not affected by a device reset")
  void discard_device();
  HRESULT reset_device(ID3D11Device *device, ID3D11DeviceContext *context);
  DirtyRegions dirty;
  HRESULT add_dirty(UINT face, const RECT *rect);
  // the device's copy is dropped, so the next draw uploads what no lock did
  void evict();
  DWORD set_lod(DWORD lod);
  DWORD lod() const { return lod_; }
  // the levels below the top one, made out of it: what a texture's own GenerateMipSubLevels asks for. D3DERR_NOTAVAILABLE
  // when this texture's format cannot be generated by the device (its levels are the game's own).
  HRESULT generate_mips();
  bool can_generate_mips() const {
    return can_generate_mips_;
  }
  bool lockable() const {
    return lockable_;
  }
  const ComPtr<ID3D11DeviceContext> &context() const {
    return context_;
  }
  ID3D11Texture2D *texture() const {
    return texture_.Get();
  }
  const D3D11_TEXTURE2D_DESC &desc() const { return desc_; }
  std::unique_ptr<MTLD3D9Surface> &surface(UINT index) {
    if (surfaces_.size() < level_count_)
      surfaces_.resize(level_count_);
    return surfaces_[index];
  }
  // the view a draw samples the texture through: its format read as D3D9 reads it, and as sRGB for
  // D3DSAMP_SRGBTEXTURE where the format has an sRGB sibling (to_dxgi_view_format)
  ID3D11ShaderResourceView *view(bool srgb = false);
  bool attachable() const { return desc_.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL); }
  ID3D11ShaderResourceView *copied_view(bool srgb, bool refresh);
  ID3D11ShaderResourceView *base_view() const {
    return view_.Get();
  }
  void sampling_changed();
  bool generates_levels() const { return generates_levels_; }
  void generate_levels();
  bool locked() const;
  bool level_locked(UINT level) const {
    return level < levels_.size() && !std::holds_alternative<std::monostate>(levels_[level].lock);
  }
  // GetDC holds the whole texture (Wine map_count / WINED3D_TEXTURE_DC_IN_USE): blocks every LockRect/GetDC.
  bool dc_held() const { return dc_held_ > 0; }
  void acquire_dc() { ++dc_held_; }
  void release_dc() {
    if (dc_held_)
      --dc_held_;
  }
  UINT level_count() const {
    return (UINT)levels_.size();
  }

private:
  struct Level {
    TextureLock lock;
    size_t offset = 0;
    size_t size = 0;
    UINT pitch = 0;
    UINT width = 0, height = 0;
  };

  ComPtr<ID3D11Texture2D> texture_;
  ComPtr<ID3D11ShaderResourceView> view_;
  ComPtr<ID3D11DeviceContext> context_;
  DWORD lod_ = 0;
  // the views a draw samples through, plain and sRGB, made when first sampled
  ComPtr<ID3D11ShaderResourceView> sample_views_[2];
  // what a draw into the texture samples instead of it
  ComPtr<ID3D11Texture2D> copy_;
  ComPtr<ID3D11ShaderResourceView> copy_views_[2];
  bool copy_stale_ = false;
  // the description the texture was made with, which a Reset makes the texture again from
  std::vector<std::unique_ptr<MTLD3D9Surface>> surfaces_;
  D3D11_TEXTURE2D_DESC desc_{};
  // Contiguous CPU shadow: Wine's cube LockRect layout keeps each face's mips packed, then 16-byte-aligns before
  // the next face (device.c test_pitch_alignment / cube pBits checks).
  std::vector<char> blob_;
  std::vector<Level> levels_;
  UINT level_count_ = 0;
  char *level_bits(Level &one) { return blob_.data() + one.offset; }
  const char *level_bits(const Level &one) const { return blob_.data() + one.offset; }
  UINT dc_held_ = 0;
  D3DPOOL pool_ = D3DPOOL_DEFAULT;
  bool lockable_ = false;
  bool dynamic_ = false;
  // a D3DLOCK_NO_DIRTY_UPDATE lock left bytes the device does not have
  bool withheld_ = false;
  // whether a draw has sampled the texture, before which every lock of a managed one is uploaded: it starts dirty
  bool sampled_ = false;
  void upload_dirty();
  D3DFORMAT format_ = D3DFMT_UNKNOWN;
  UINT pixel_bytes_ = 0;
  // how many bytes a four-by-four block of a compressed format takes, 0 for a format stored as pixels
  UINT block_bytes_ = 0;
  // whether the device can make the levels below the top one out of it (D3D11_FORMAT_SUPPORT_MIP_AUTOGEN): the ones a
  // compressed format has are always the game's own blocks
  bool can_generate_mips_ = false;
  // the texture has levels the game does not see (D3DUSAGE_AUTOGENMIPMAP), and they are older than the game's one
  bool generates_levels_ = false;
  bool levels_stale_ = false;
  // copies the generated chain back into levels_, so a lock after GenerateMipSubLevels reads what the GPU holds
  HRESULT refresh_cpu_levels();
};

class MTLD3D9Texture final : private Object9,
                             public BaseTexture9<IDirect3DTexture9>,
                             public IMTLD3D9LockTarget {
public:
  // `usage` is the D3D9 usage the texture was made with (a render target, and nothing else yet): a level's surface
  // says what its texture's description says
  MTLD3D9Texture(
      IDirect3DDevice9 *device, ComPtr<ID3D11Texture2D> texture, ComPtr<ID3D11ShaderResourceView> view,
      const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, D3DPOOL pool, UINT levels,
      bool can_generate_mips, DWORD usage = 0, void *user_memory = nullptr, UINT user_pitch = 0
  );
  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override {
    return Object9::AddRef();
  }
  ULONG STDMETHODCALLTYPE Release() override {
    return Object9::Release();
  }

  // IMTLD3D9Texture
  void add_private_ref() override { Object9::AddRefPrivate(); }
  void release_private_ref() override { Object9::ReleasePrivate(); }
  ID3D11ShaderResourceView *view(bool srgb = false) override {
    return storage_.view(srgb);
  }
  bool attachable() const override { return storage_.attachable(); }
  ID3D11ShaderResourceView *copied_view(bool srgb, bool refresh) override { return storage_.copied_view(srgb, refresh); }
  ID3D11Texture2D *texture() override {
    return storage_.texture();
  }
  D3DRESOURCETYPE dimension() const override {
    return D3DRTYPE_TEXTURE;
  }
  void sampling_changed() override {
    storage_.sampling_changed();
  }
  bool generates_levels() const override { return storage_.generates_levels(); }
  void generate_levels() override { storage_.generate_levels(); }
  D3DPOOL pool() override {
    return pool_;
  }
  bool managed() override {
    return pool_ == D3DPOOL_MANAGED;
  }
  DWORD most_detailed() const override { return storage_.lod(); }
  const DirtyRegions &dirty_regions() const override { return storage_.dirty; }
  // the application writes memory of its own without a lock
  void clear_dirty_regions() override {
    if (!user_memory_)
      storage_.dirty.regions.clear();
  }

  // IMTLD3D9LockTarget: a level of this texture locked through its surface
  HRESULT lock_level(UINT level, const RECT *rect, D3DLOCKED_RECT *locked, DWORD flags) override;
  HRESULT unlock_level(UINT level) override;
  HRESULT peek_level(UINT level, D3DLOCKED_RECT *locked) override { return storage_.peek_level(level, locked); }
  void acquire_dc() override;
  void release_dc() override;
  bool texture_busy() const override { return storage_.locked() || storage_.dc_held(); }
  bool level_locked(UINT level) const override { return storage_.level_locked(level); }

  // IDirect3DResource9
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void *data, DWORD *size) override;
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override;
  DWORD STDMETHODCALLTYPE SetPriority(DWORD priority) override;
  DWORD STDMETHODCALLTYPE GetPriority() override;
  void STDMETHODCALLTYPE PreLoad() override;
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override;

  // IDirect3DBaseTexture9
  DWORD STDMETHODCALLTYPE SetLOD(DWORD lod) override;
  DWORD STDMETHODCALLTYPE GetLOD() override;
  DWORD STDMETHODCALLTYPE GetLevelCount() override;
  HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE filter_type) override;
  D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override;
  void STDMETHODCALLTYPE GenerateMipSubLevels() override;

  // IDirect3DTexture9
  HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DSURFACE_DESC *desc) override;
  HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT level, IDirect3DSurface9 **surface_level) override;
  HRESULT STDMETHODCALLTYPE LockRect(UINT level, D3DLOCKED_RECT *locked, const RECT *rect, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE UnlockRect(UINT level) override;
  HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT *dirty_rect) override;

  D3DFORMAT format() const {
    return format_;
  }
  D3DFORMAT d3d9_format() const override {
    return format_;
  }
  D3DPOOL pool() const {
    return pool_;
  }

private:
  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  // a managed texture is registered with its device, so a Reset finds it and puts its levels onto the device it makes
  DeviceResourceRef resources_;
  PrivateData9 private_data_;
  Texture9Storage storage_;
  D3DFORMAT format_ = D3DFMT_UNKNOWN;
  D3DPOOL pool_ = D3DPOOL_DEFAULT;
  DWORD usage_ = 0;
  DWORD levels_count_ = 1;
  DWORD priority_ = 0;
  D3DTEXTUREFILTERTYPE autogen_filter_ = D3DTEXF_LINEAR;
  // D3D9Ex SYSTEMMEM with a non-null shared handle locks the caller's block directly.
  void *user_memory_ = nullptr;
  UINT user_pitch_ = 0;
  // GetSurfaceLevel's surfaces, owned here and sharing this texture's public count

  // a texture stays bound after its last public Release (Wine visual.c volume_srgb_test draws with one)
  void on_last_reference() override { device_ref_.detach(); }
};

// a cube texture: six square faces as a D3D11 TEXTURECUBE. each face's mip is a surface whose array slice is that
// face (D3DCUBEMAP_FACES) and whose level is the mip, so a lock through GetCubeMapSurface is the same lock as
// LockRect(face, level) (Microsoft Learn, IDirect3DCubeTexture9)
class MTLD3D9CubeTexture final : private Object9,
                                 public BaseTexture9<IDirect3DCubeTexture9>,
                                 public IMTLD3D9LockTarget {
public:
  MTLD3D9CubeTexture(
      IDirect3DDevice9 *device, ComPtr<ID3D11Texture2D> texture, ComPtr<ID3D11ShaderResourceView> view,
      const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, D3DPOOL pool, UINT levels,
      bool can_generate_mips, DWORD usage = 0
  );
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override { return Object9::AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }

  void add_private_ref() override { Object9::AddRefPrivate(); }
  void release_private_ref() override { Object9::ReleasePrivate(); }
  ID3D11ShaderResourceView *view(bool srgb = false) override { return storage_.view(srgb); }
  bool attachable() const override { return storage_.attachable(); }
  ID3D11ShaderResourceView *copied_view(bool srgb, bool refresh) override { return storage_.copied_view(srgb, refresh); }
  ID3D11Texture2D *texture() override { return storage_.texture(); }
  D3DRESOURCETYPE dimension() const override { return D3DRTYPE_CUBETEXTURE; }
  D3DFORMAT d3d9_format() const override { return format_; }
  void sampling_changed() override { storage_.sampling_changed(); }
  bool generates_levels() const override { return storage_.generates_levels(); }
  void generate_levels() override { storage_.generate_levels(); }
  D3DPOOL pool() override { return pool_; }
  bool managed() override { return pool_ == D3DPOOL_MANAGED; }
  DWORD most_detailed() const override { return storage_.lod(); }
  const DirtyRegions &dirty_regions() const override { return storage_.dirty; }
  void clear_dirty_regions() override { storage_.dirty.regions.clear(); }

  HRESULT lock_level(UINT level, const RECT *rect, D3DLOCKED_RECT *locked, DWORD flags) override;
  HRESULT unlock_level(UINT level) override;
  HRESULT peek_level(UINT level, D3DLOCKED_RECT *locked) override { return storage_.peek_level(level, locked); }
  void acquire_dc() override;
  void release_dc() override;
  bool texture_busy() const override { return storage_.locked() || storage_.dc_held(); }
  bool level_locked(UINT level) const override { return storage_.level_locked(level); }

  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void *data, DWORD *size) override;
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override;
  DWORD STDMETHODCALLTYPE SetPriority(DWORD priority) override;
  DWORD STDMETHODCALLTYPE GetPriority() override;
  void STDMETHODCALLTYPE PreLoad() override;
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override;
  DWORD STDMETHODCALLTYPE SetLOD(DWORD lod) override;
  DWORD STDMETHODCALLTYPE GetLOD() override;
  DWORD STDMETHODCALLTYPE GetLevelCount() override;
  HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE filter_type) override;
  D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override;
  void STDMETHODCALLTYPE GenerateMipSubLevels() override;
  HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DSURFACE_DESC *desc) override;
  HRESULT STDMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES face, UINT level, IDirect3DSurface9 **surface) override;
  HRESULT STDMETHODCALLTYPE LockRect(D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT *locked, const RECT *rect,
                                     DWORD flags) override;
  HRESULT STDMETHODCALLTYPE UnlockRect(D3DCUBEMAP_FACES face, UINT level) override;
  HRESULT STDMETHODCALLTYPE AddDirtyRect(D3DCUBEMAP_FACES face, const RECT *dirty_rect) override;

private:
  UINT subresource(D3DCUBEMAP_FACES face, UINT level) const { return D3D11CalcSubresource(level, face, storage_.desc().MipLevels); }
  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  DeviceResourceRef resources_;
  PrivateData9 private_data_;
  Texture9Storage storage_;
  D3DFORMAT format_ = D3DFMT_UNKNOWN;
  D3DPOOL pool_ = D3DPOOL_DEFAULT;
  DWORD usage_ = 0;
  DWORD levels_count_ = 1;
  DWORD priority_ = 0;
  D3DTEXTUREFILTERTYPE autogen_filter_ = D3DTEXF_LINEAR;

  void on_last_reference() override { device_ref_.detach(); }
};

// a volume texture: a D3D11 TEXTURE3D the CPU authors with LockBox and a draw samples through tex3D / dcl_volume
// (Microsoft Learn, IDirect3DDevice9::CreateVolumeTexture, IDirect3DVolumeTexture9::LockBox)
class Volume9Storage {
public:
  Volume9Storage(
      ComPtr<ID3D11Texture3D> texture, const ComPtr<ID3D11ShaderResourceView> &view,
      const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, D3DPOOL pool, bool lockable, bool dynamic = false
  );
  // CPU-only SCRATCH/SYSTEMMEM volume when Metal has no matching Texture3D format (YUY2, etc.).
  Volume9Storage(D3DFORMAT format, D3DPOOL pool, UINT width, UINT height, UINT depth, UINT levels, bool dynamic = false);
  HRESULT lock(UINT level, const D3DBOX *box, D3DLOCKED_BOX *locked, DWORD flags);
  HRESULT unlock();
  void discard_device();
  HRESULT reset_device(ID3D11Device *device, ID3D11DeviceContext *context);
  DirtyRegions dirty;
  HRESULT add_dirty(const D3DBOX *box);
  void evict();
  DWORD set_lod(DWORD lod);
  DWORD lod() const { return lod_; }
  ID3D11Texture3D *texture() const { return texture_.Get(); }
  ID3D11ShaderResourceView *view();
  UINT level_count() const { return (UINT)levels_.size(); }

private:
  void init_levels(UINT width, UINT height, UINT depth, UINT levels);
  void upload_dirty();
  struct Level {
    std::vector<char> bytes;
    UINT pitch = 0;
    UINT slice_pitch = 0;
    UINT width = 0, height = 0, depth = 0;
  };
  ComPtr<ID3D11Texture3D> texture_;
  ComPtr<ID3D11ShaderResourceView> view_;
  ComPtr<ID3D11DeviceContext> context_;
  DWORD lod_ = 0;
  D3D11_TEXTURE3D_DESC desc_{};
  std::vector<Level> levels_;
  TextureLock lock_;
  D3DPOOL pool_ = D3DPOOL_DEFAULT;
  bool lockable_ = false;
  bool dynamic_ = false;
  bool withheld_ = false;
  bool sampled_ = false;
  D3DFORMAT format_ = D3DFMT_UNKNOWN;
  UINT pixel_bytes_ = 0;
};

class MTLD3D9VolumeTexture;

class MTLD3D9Volume final : private Object9, public IDirect3DVolume9 {
public:
  MTLD3D9Volume(MTLD3D9VolumeTexture *parent, UINT level);
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  // the volume shares the volume texture's public count (Wine's test_refcount); out of line because the parent
  // class is defined below
  ULONG STDMETHODCALLTYPE AddRef() override;
  ULONG STDMETHODCALLTYPE Release() override;
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void *data, DWORD *size) override;
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override;
  HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void **container) override;
  HRESULT STDMETHODCALLTYPE GetDesc(D3DVOLUME_DESC *desc) override;
  HRESULT STDMETHODCALLTYPE LockBox(D3DLOCKED_BOX *locked, const D3DBOX *box, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE UnlockBox() override;

private:
  MTLD3D9VolumeTexture *texture_ = nullptr;
  UINT level_ = 0;
  PrivateData9 private_data_;
};

class MTLD3D9VolumeTexture final : private Object9,
                                   public BaseTexture9<IDirect3DVolumeTexture9> {
public:
  MTLD3D9VolumeTexture(
      IDirect3DDevice9 *device, ComPtr<ID3D11Texture3D> texture, ComPtr<ID3D11ShaderResourceView> view,
      const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, D3DPOOL pool, UINT levels, DWORD usage = 0
  );
  // SYSTEMMEM/SCRATCH volume with no Metal Texture3D (YUY2 and other CPU-only formats).
  MTLD3D9VolumeTexture(
      IDirect3DDevice9 *device, D3DFORMAT format, D3DPOOL pool, UINT width, UINT height, UINT depth, UINT levels,
      DWORD usage = 0
  );
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override { return Object9::AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }

  void add_private_ref() override { Object9::AddRefPrivate(); }
  void release_private_ref() override { Object9::ReleasePrivate(); }
  ID3D11ShaderResourceView *view(bool srgb = false) override;
  ID3D11Texture2D *texture() override { return nullptr; }
  ID3D11Texture3D *volume() override { return storage_.texture(); }
  D3DRESOURCETYPE dimension() const override { return D3DRTYPE_VOLUMETEXTURE; }
  D3DFORMAT d3d9_format() const override { return format_; }
  D3DPOOL pool() override { return pool_; }
  bool managed() override { return pool_ == D3DPOOL_MANAGED; }
  DWORD most_detailed() const override { return storage_.lod(); }
  const DirtyRegions &dirty_regions() const override { return storage_.dirty; }
  void clear_dirty_regions() override { storage_.dirty.regions.clear(); }

  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void *data, DWORD *size) override;
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override;
  DWORD STDMETHODCALLTYPE SetPriority(DWORD priority) override;
  DWORD STDMETHODCALLTYPE GetPriority() override;
  void STDMETHODCALLTYPE PreLoad() override;
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override;
  DWORD STDMETHODCALLTYPE SetLOD(DWORD lod) override;
  DWORD STDMETHODCALLTYPE GetLOD() override;
  DWORD STDMETHODCALLTYPE GetLevelCount() override;
  HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE filter_type) override;
  D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override;
  void STDMETHODCALLTYPE GenerateMipSubLevels() override;
  HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DVOLUME_DESC *desc) override;
  HRESULT STDMETHODCALLTYPE GetVolumeLevel(UINT level, IDirect3DVolume9 **volume_level) override;
  HRESULT STDMETHODCALLTYPE LockBox(UINT level, D3DLOCKED_BOX *locked, const D3DBOX *box, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE UnlockBox(UINT level) override;
  HRESULT STDMETHODCALLTYPE AddDirtyBox(const D3DBOX *dirty_box) override;

private:
  friend class MTLD3D9Volume;
  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  DeviceResourceRef resources_;
  PrivateData9 private_data_;
  Volume9Storage storage_;
  D3DFORMAT format_ = D3DFMT_UNKNOWN;
  UINT width_ = 0, height_ = 0, depth_ = 0;
  D3DPOOL pool_ = D3DPOOL_DEFAULT;
  DWORD usage_ = 0;
  DWORD levels_count_ = 1;
  DWORD priority_ = 0;
  std::vector<std::unique_ptr<MTLD3D9Volume>> volume_levels_;
  // the views a draw samples through, plain and sRGB, and the view they were made from (a Reset makes another)
  ComPtr<ID3D11ShaderResourceView> sample_views_[2];
  ID3D11ShaderResourceView *sample_views_of_ = nullptr;

  void on_last_reference() override { device_ref_.detach(); }
};

// the sampler a texture stage samples through: D3D9's sampler states as the D3D11 sampler they make, made on demand and
// remade when a value changes. a value D3D11 has no sampler for is refused rather than sampled as something else.
class SamplerState9 {
public:
  static bool supported(D3DSAMPLERSTATETYPE type);
  static bool usable_value(D3DSAMPLERSTATETYPE type, DWORD value);
  // every type the device takes, which is what a state block enumerates
  static const D3DSAMPLERSTATETYPE *all_types(UINT &count);

  HRESULT set(D3DSAMPLERSTATETYPE type, DWORD value);
  HRESULT get(D3DSAMPLERSTATETYPE type, DWORD *value) const;
  // the sampler the values make, or nullptr when the device would not make one; the three filter picks become the
  // closest D3D11 filter to them rather than a refusal (d3d9_texture.cpp). `lod` is the level the texture starts at
  ID3D11SamplerState *state(ID3D11Device *device, DWORD lod);
  // D3DSAMP_SRGBTEXTURE: the texture is read through its sRGB view (DXVK reads bit 0 of it)
  bool srgb() const {
    return (srgb_texture_ & 1) != 0;
  }
  // the bias ATI's drivers take as FETCH4, in place of a bias
  bool fetches4() const { return mip_lod_bias_ == MAKEFOURCC('G', 'E', 'T', '4'); }

private:
  // what D3D9's device starts with (its documented defaults for these states)
  D3DTEXTUREFILTERTYPE min_filter_ = D3DTEXF_POINT;
  D3DTEXTUREFILTERTYPE mag_filter_ = D3DTEXF_POINT;
  D3DTEXTUREFILTERTYPE mip_filter_ = D3DTEXF_NONE;
  D3DTEXTUREADDRESS address_u_ = D3DTADDRESS_WRAP;
  D3DTEXTUREADDRESS address_v_ = D3DTADDRESS_WRAP;
  D3DTEXTUREADDRESS address_w_ = D3DTADDRESS_WRAP;
  DWORD max_anisotropy_ = 1;
  DWORD mip_lod_bias_ = 0;
  DWORD max_mip_level_ = 0;
  DWORD border_color_ = 0;
  DWORD srgb_texture_ = 0;
  DWORD element_index_ = 0;
  DWORD dmap_offset_ = 0;

  ComPtr<ID3D11SamplerState> sampler_;
  bool current_ = false;
  // the level sampler_ is held to without a mip filter
  DWORD only_level_ = 0;
};

// a texture stage: its operations, their arguments and what it does with its coordinates, which the fixed function's
// programs are written from (d3d9_ff_program.cpp)
class TextureStageState9 {
public:
  TextureStageState9() = default;
  // stage 0 defaults to MODULATE/SELECTARG1; later stages default to DISABLE for both colour and alpha. The
  // texcoord index defaults to the stage number (Wine device.c test_texture_stage_states)
  explicit TextureStageState9(DWORD colour_op, DWORD texcoord_index = 0)
      : colour_op_(colour_op), alpha_op_(colour_op == D3DTOP_DISABLE ? D3DTOP_DISABLE : D3DTOP_SELECTARG1),
        texcoord_index_(texcoord_index) {}

  static bool supported(D3DTEXTURESTAGESTATETYPE type);
  static bool usable_value(D3DTEXTURESTAGESTATETYPE type, DWORD value);
  // every type the device takes, which is what a state block enumerates
  static const D3DTEXTURESTAGESTATETYPE *all_types(UINT &count);

  HRESULT set(D3DTEXTURESTAGESTATETYPE type, DWORD value);
  HRESULT get(D3DTEXTURESTAGESTATETYPE type, DWORD *value) const;

  // the bump-environment matrix, luminance scale and luminance offset the stage's D3DTSS_BUMPENV* states carry, as
  // the floats those DWORDs hold
  void bump_env(float matrix[4], float &lscale, float &loffset) const;
  DWORD colour_op() const {
    return colour_op_;
  }
  DWORD colour_arg1() const {
    return colour_arg1_;
  }
  DWORD colour_arg2() const {
    return colour_arg2_;
  }
  DWORD alpha_op() const {
    return alpha_op_;
  }
  DWORD alpha_arg1() const {
    return alpha_arg1_;
  }
  DWORD alpha_arg2() const {
    return alpha_arg2_;
  }
  DWORD colour_arg0() const {
    return colour_arg0_;
  }
  DWORD alpha_arg0() const {
    return alpha_arg0_;
  }
  DWORD result_arg() const {
    return result_arg_;
  }
  DWORD constant_value() const {
    return constant_;
  }
  DWORD texcoord_index() const {
    return texcoord_index_;
  }
  DWORD texture_transform_flags() const {
    return texture_transform_flags_;
  }
  // whether this stage is skipped while no texture is bound: "when a texture stage has D3DTSS_COLORARG1 equal to
  // D3DTA_TEXTURE and the texture pointer for the stage is NULL, this stage and all stages after it are not processed"
  // (Microsoft Learn, Texture Blending), which for stage 0 is the vertex colour the frame already carries
  bool skipped_without_texture() const {
    return colour_arg1_ == D3DTA_TEXTURE;
  }

private:
  // what D3D9's device starts with for stage 0 (its documented defaults: MODULATE of the texture and the current
  // colour, and the texture's own alpha). a later stage starts DISABLE, which is D3D9's default past stage 0
  DWORD colour_op_ = D3DTOP_MODULATE;
  DWORD colour_arg1_ = D3DTA_TEXTURE;
  DWORD colour_arg2_ = D3DTA_CURRENT;
  DWORD alpha_op_ = D3DTOP_SELECTARG1;
  DWORD alpha_arg1_ = D3DTA_TEXTURE;
  DWORD alpha_arg2_ = D3DTA_CURRENT;
  DWORD colour_arg0_ = D3DTA_CURRENT;
  DWORD alpha_arg0_ = D3DTA_CURRENT;
  DWORD result_arg_ = D3DTA_CURRENT;
  DWORD constant_ = 0;
  DWORD bump_env_mat00_ = 0;
  DWORD bump_env_mat01_ = 0;
  DWORD bump_env_mat10_ = 0;
  DWORD bump_env_mat11_ = 0;
  DWORD bump_env_lscale_ = 0;
  DWORD bump_env_loffset_ = 0;
  DWORD texcoord_index_ = 0;
  DWORD texture_transform_flags_ = D3DTTFF_DISABLE;
};

} // namespace mullion::d3d9
