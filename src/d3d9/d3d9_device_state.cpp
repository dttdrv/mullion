// the device state's own arithmetic: the three transforms, their composition and a Reset's defaults (d3d9_device_state.hpp)
#include "d3d9_device_state.hpp"
#include <cmath>
#include <cstring>
#include <utility>

namespace mullion::d3d9 {

DeviceState::DeviceState() {
  reset();
}

void
DeviceState::reset() {
  render_ = RenderState();
  lights_ = Lights();
  view_ = projection_ = identity_matrix();
  for (auto &world : world_)
    world = identity_matrix();
  normals_.reset();
  for (UINT at = 0; at < 8; at++)
    texture_[at] = identity_matrix();
  world_view_projection_current_ = false;
  cached_vertex_blend_ = 0xFFFFFFFF;
  memset(clip_planes_, 0, sizeof(clip_planes_));
}

namespace {

// the inverse of a 4x4 matrix by Gauss-Jordan elimination with partial pivoting, in doubles: false for a matrix that has
// none
bool
invert(const D3DMATRIX &matrix, double inverse[4][4]) {
  double work[4][8];
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++) {
      work[row][column] = matrix.m[row][column];
      work[row][column + 4] = row == column ? 1.0 : 0.0;
    }
  for (int column = 0; column < 4; column++) {
    int pivot = column;
    for (int row = column + 1; row < 4; row++)
      if (fabs(work[row][column]) > fabs(work[pivot][column]))
        pivot = row;
    if (fabs(work[pivot][column]) < 1e-12)
      return false;
    if (pivot != column)
      for (int at = 0; at < 8; at++)
        std::swap(work[pivot][at], work[column][at]);
    const double scale = 1.0 / work[column][column];
    for (int at = 0; at < 8; at++)
      work[column][at] *= scale;
    for (int row = 0; row < 4; row++) {
      if (row == column)
        continue;
      const double factor = work[row][column];
      for (int at = 0; at < 8; at++)
        work[row][at] -= factor * work[column][at];
    }
  }
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++)
      inverse[row][column] = work[row][column + 4];
  return true;
}

} // namespace

bool
DeviceState::clip_space_planes(bool world_space, float out[kClipPlanes * 4]) const {
  const DWORD enabled = render_.clip_plane_enable();
  if (!enabled)
    return false;
  memset(out, 0, kClipPlanes * 4 * sizeof(float));
  // a world position w becomes the clip position w * View * Projection (a row vector times M), and dot(w * M, q) is
  // dot(w, M q): the clip-space plane q whose M q is the world plane is the inverse of M times it
  double inverse[4][4] = {};
  if (world_space) {
    D3DMATRIX view_projection{};
    for (int row = 0; row < 4; row++)
      for (int column = 0; column < 4; column++) {
        float sum = 0.0f;
        for (int at = 0; at < 4; at++)
          sum += view_.m[row][at] * projection_.m[at][column];
        view_projection.m[row][column] = sum;
      }
    if (!invert(view_projection, inverse)) {
      ERR_ONCE("D3D9: the view and projection matrices have no inverse, so the user clip planes cannot be carried to "
               "clip space; the draw is not clipped by them.");
      return false;
    }
  }
  for (UINT plane = 0; plane < kClipPlanes; plane++) {
    if (!(enabled & (1u << plane)))
      continue;
    for (UINT row = 0; row < 4; row++) {
      if (!world_space) {
        out[plane * 4 + row] = clip_planes_[plane][row];
        continue;
      }
      double sum = 0.0;
      for (UINT at = 0; at < 4; at++)
        sum += inverse[row][at] * clip_planes_[plane][at];
      out[plane * 4 + row] = (float)sum;
    }
  }
  return true;
}

// a matrix a caller may write is one the composition no longer matches
D3DMATRIX *
DeviceState::transform(D3DTRANSFORMSTATETYPE state) {
  D3DMATRIX *slot = const_cast<D3DMATRIX *>(std::as_const(*this).transform(state));
  if (slot)
    world_view_projection_current_ = false;
  if (normals_ && slot && state >= D3DTS_WORLD)
    normals_->dirty.set(state - D3DTS_WORLD);
  return slot;
}

std::span<const D3DMATRIX>
DeviceState::normal_matrices(size_t count) {
  if (!normals_) {
    normals_ = std::make_unique_for_overwrite<NormalPalette>();
    normals_->dirty.set();
  }
  if (normals_->dirty.any()) {
    for (size_t at = 0; at < count; ++at) {
      if (normals_->dirty[at]) {
        normals_->matrices[at] = normal_transform(world_[at]);
        normals_->dirty.reset(at);
      }
    }
  }
  return std::span{normals_->matrices}.first(count);
}

const D3DMATRIX *
DeviceState::transform(D3DTRANSFORMSTATETYPE state) const {
  const UINT which = (UINT)state;
  // D3DTS_WORLD is D3DTS_WORLDMATRIX(0), and the 256 matrices run from there (Microsoft Learn, D3DTS_WORLDMATRIX)
  if (which >= (UINT)D3DTS_WORLDMATRIX(0) && which < (UINT)D3DTS_WORLDMATRIX(std::size(world_)))
    return &world_[which - (UINT)D3DTS_WORLDMATRIX(0)];
  switch (which) {
  case D3DTS_VIEW:
    return &view_;
  case D3DTS_PROJECTION:
    return &projection_;
  default:
    if (which >= D3DTS_TEXTURE0 && which <= D3DTS_TEXTURE7)
      return &texture_[which - D3DTS_TEXTURE0];
    return nullptr;
  }
}

void
DeviceState::multiply(D3DTRANSFORMSTATETYPE state, const D3DMATRIX &matrix) {
  D3DMATRIX *slot = transform(state);
  if (!slot)
    return;
  const D3DMATRIX current = *slot;
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++) {
      float sum = 0.0f;
      for (int at = 0; at < 4; at++)
        sum += matrix.m[row][at] * current.m[at][column];
      slot->m[row][column] = sum;
    }
}

void
DeviceState::lighting_constants(
    DWORD fvf, LightConstants &out, const D3DMATRIX &world, TextureCoordinates *coordinates
) const {
  lights_.constants(world, view_, render_, fvf, out, coordinates);
}

// only the legacy single-input path interpolates world matrices.
D3DMATRIX
DeviceState::blended_world(bool vertex_tween) const {
  if (vertex_tween || render_.vertex_blend() != D3DVBF_TWEENING)
    return world_[0];
  const float factor = render_.tween_factor();
  D3DMATRIX world{};
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++)
      world.m[row][column] =
          world_[0].m[row][column] + (world_[1].m[row][column] - world_[0].m[row][column]) * factor;
  return world;
}

void
DeviceState::view_projection(float out[16]) const {
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++) {
      float sum = 0.0f;
      for (int at = 0; at < 4; at++)
        sum += view_.m[row][at] * projection_.m[at][column];
      out[row * 4 + column] = sum;
    }
}

FogCoordinate
DeviceState::fog_coordinate(const D3DVIEWPORT9 &viewport) const {
  const auto &m = projection_.m;
  if (render_.fog_table_mode() != D3DFOG_NONE) {
    const bool affine = m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f && m[3][3] == 1.0f;
    return affine ? FogCoordinate{} : FogCoordinate{0.0f, 1.0f, 0.0f};
  }
  // clip w = eye z * m[2][3] + m[3][3]
  if (m[2][3] != 0.0f)
    return {0.0f, 1.0f / m[2][3], -m[3][3] / m[2][3]};
  // w is m[3][3] everywhere, and clip z = eye z * m[2][2] + m[3][2]. a projection that flattens z has lost the
  // distance, and the device's z stands in for it
  if (m[2][2] == 0.0f)
    return {};
  const D3D11_VIEWPORT placed = to_d3d11_viewport(viewport, viewport.MinZ, viewport.MaxZ);
  const float scale = m[3][3] / ((placed.MaxDepth - placed.MinDepth) * m[2][2]);
  return {scale, 0.0f, -placed.MinDepth * scale - m[3][2] / m[2][2]};
}

const float *
DeviceState::world_view_projection(bool vertex_tween) const {
  const DWORD blend = vertex_tween ? D3DVBF_DISABLE : render_.vertex_blend();
  const DWORD tween = blend == D3DVBF_TWEENING ? render_.tween_factor_bits() : 0;
  if (world_view_projection_current_ && cached_vertex_blend_ == blend && cached_tween_ == tween)
    return world_view_projection_;
  const D3DMATRIX world = blended_world(vertex_tween);
  D3DMATRIX world_view{};
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++) {
      float sum = 0.0f;
      for (int at = 0; at < 4; at++)
        sum += world.m[row][at] * view_.m[at][column];
      world_view.m[row][column] = sum;
    }
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++) {
      float sum = 0.0f;
      for (int at = 0; at < 4; at++)
        sum += world_view.m[row][at] * projection_.m[at][column];
      world_view_projection_[row * 4 + column] = sum;
    }
  world_view_projection_current_ = true;
  cached_vertex_blend_ = blend;
  cached_tween_ = tween;
  return world_view_projection_;
}

} // namespace mullion::d3d9
