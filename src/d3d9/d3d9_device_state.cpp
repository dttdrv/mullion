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
    if (!invert(view_projection(), inverse)) {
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
  *slot = multiplied(matrix, *slot);
}

void
DeviceState::lighting_constants(const FixedInputs &inputs, VertexWorld by, LightConstants &out) const {
  lights_.constants(world(by), view_, render_, inputs, out);
}

D3DMATRIX
DeviceState::world(VertexWorld by) const {
  if (by == VertexWorld::Blended)
    return identity_matrix();
  if (by == VertexWorld::Tweened || render_.vertex_blend() != D3DVBF_TWEENING)
    return world_[0];
  const float factor = render_.tween_factor();
  D3DMATRIX world{};
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++)
      world.m[row][column] =
          world_[0].m[row][column] + (world_[1].m[row][column] - world_[0].m[row][column]) * factor;
  return world;
}

D3DMATRIX
DeviceState::view_projection() const {
  return multiplied(view_, projection_);
}

FogCoordinate
DeviceState::fog_coordinate() const {
  const auto &m = projection_.m;
  const bool affine = m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f && m[3][3] == 1.0f;
  return affine ? FogCoordinate{} : FogCoordinate{0.0f, 1.0f, 0.0f};
}

void
DeviceState::compose(VertexWorld by) const {
  const bool blended = by == VertexWorld::Blended;
  const DWORD tween =
      by == VertexWorld::State && render_.vertex_blend() == D3DVBF_TWEENING ? render_.tween_factor_bits() : 0;
  if (world_view_projection_current_ && cached_blended_ == blended && cached_tween_ == tween)
    return;
  world_view_ = multiplied(world(by), view_);
  world_view_projection_ = multiplied(world_view_, projection_);
  world_view_projection_current_ = true;
  eye_normal_current_ = false;
  cached_blended_ = blended;
  cached_tween_ = tween;
}

const D3DMATRIX &
DeviceState::eye_normal(VertexWorld by) const {
  compose(by);
  if (!eye_normal_current_) {
    eye_normal_ = normal_transform(world_view_);
    eye_normal_current_ = true;
  }
  return eye_normal_;
}

D3DMATRIX
multiplied(const D3DMATRIX &a, const D3DMATRIX &b) {
  D3DMATRIX out;
  for (int row = 0; row < 4; row++)
    for (int column = 0; column < 4; column++) {
      float sum = 0.0f;
      for (int at = 0; at < 4; at++)
        sum += a.m[row][at] * b.m[at][column];
      out.m[row][column] = sum;
    }
  return out;
}

D3DMATRIX
normal_transform(const D3DMATRIX &matrix) {
  double inverse[4][4];
  if (!invert(matrix, inverse))
    return matrix;
  D3DMATRIX out{};
  for (int row = 0; row < 3; row++)
    for (int column = 0; column < 3; column++)
      out.m[row][column] = (float)inverse[column][row];
  return out;
}

} // namespace mullion::d3d9
