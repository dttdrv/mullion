// contract: a patch whose mesh threadgroups each make a part of it (air_tessellation.metal's tess_part) has the
// reference tessellator's triangles, lines and points (D3D11.3 11.7), each its domain locations in clockwise order, in
// whatever order they come (11.7.9). a part has no more vertices and primitives than the pipeline's mesh
// (tessellation_part_mesh), a patch no more parts than the pipeline's grid has room for its workloads, and every corner
// names one of the part's vertices. a primitive is culled when all its vertices are behind one cull distance. this runs
// the object stage's record and the mesh stage's threads as the GPU does, a lane at a time, with the templates the
// device makes (src/mullion/mullion_tessellation_templates.cpp), for whatever largest factor the hull shader declares.
#include "../tessellator.hpp"
#include "tessellation_limits.hpp"
#include "mullion_tessellation_templates.hpp"
// last: it names Metal's address spaces away
#include "metal_stdlib"
#include "air_tessellation.metal"

using namespace tessellator;
using Corner = std::array<uint32_t, 2>;
// unused corners of points and lines stay zero
using Primitive = std::array<Corner, 3>;

static Corner
corner(float2 at) {
  Corner c;
  memcpy(&c[0], &at.x, 4);
  memcpy(&c[1], &at.y, 4);
  return c;
}

static Primitive
primitive(Primitive p, int corners) {
  return corners == 3 ? std::min({p, Primitive{p[1], p[2], p[0]}, Primitive{p[2], p[0], p[1]}}) : p;
}

static std::vector<Primitive>
expected(Domain domain, Partitioning partitioning, const Factors &patch, int corners) {
  float factors[6];
  for (uint32_t i = 0; i < edges[domain]; i++)
    factors[i] = patch[i];
  for (uint32_t i = 0; i < insides[domain]; i++)
    factors[edges[domain] + i] = patch[4 + i];
  std::vector<Primitive> out;
  if (corners == 1) {
    for (auto &p : reference::points(domain, partitioning, factors))
      out.push_back({corner({p.u, p.v})});
  } else {
    auto at = reference::corners(domain, partitioning, factors, corners);
    for (size_t i = 0; i + corners <= at.size(); i += corners) {
      Primitive p{};
      for (int c = 0; c < corners; c++)
        p[c] = corner({at[i + c].u, at[i + c].v});
      out.push_back(primitive(p, corners));
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

int
main() {
  using namespace mullion::dxbc;
  auto &words = mullion::TessellationTemplates();
  const uint *templates = words.data();
  unsigned failures = 0;
  size_t patches = 0, whole = 0, primitives = 0, vertices = 0;
  if (words.size() < size_t(template_meshlets) || words[0] != uint(template_version)) {
    printf("failed: no templates\n");
    return 1;
  }
  for (float declared : {64.0f, 17.5f, 8.0f, 3.0f, 1.0f})
  for (Domain domain : {reference::isoline, reference::triangle, reference::quad})
    for (Partitioning partitioning :
         {reference::integer, reference::pow2, reference::fractional_odd, reference::fractional_even}) {
      // the tokenized program's names for them follow its undefined ones
      auto sb_domain = microsoft::D3D11_SB_TESSELLATOR_DOMAIN(domain + 1);
      auto sb_partitioning = microsoft::D3D11_SB_TESSELLATOR_PARTITIONING(partitioning + 1);
      uint32_t most_segments = get_integer_factor(declared, sb_partitioning);
      int room = get_max_potential_workload_count(most_segments, sb_domain, sb_partitioning);
      int sides = domain == reference::quad ? 4 : domain == reference::triangle ? 3 : 2;
      auto fail = [&](const char *what, const Factors &f, size_t got, size_t want) {
        if (failures++ < 8)
          printf("%s, %s, at most %g, factors %g %g %g %g, inside %g %g: %s: %zu, want %zu\n", domain_names[domain],
                 partitioning_names[partitioning], declared, f[0], f[1], f[2], f[3], f[4], f[5], what, got, want);
      };
      std::vector<Factors> all(std::begin(alone), std::end(alone));
      all.insert(all.end(), std::begin(lines_alone), std::end(lines_alone));
      for (uint32_t seed = 1; seed <= 48; seed++)
        for (auto &patch : draw_patches(domain, seed))
          all.push_back(patch);
      for (uint32_t factor = 1; factor <= most_segments; factor++) {
        Factors uniform{};
        uniform.fill(factor);
        all.push_back(uniform);
        for (float inside : {1.0f, float(factor) + 0.5f, float(most_segments)})
          all.push_back({float(factor), 1, float(most_segments), float(factor) + 0.5f, inside, float(factor)});
      }
      for (auto f : all) {
        // the hull stage's cap, which a NaN passes
        for (auto &factor : f)
          factor = factor > declared ? declared : factor;
        for (int corners : {1, sides == 2 ? 2 : 3}) {
          auto mesh_size = tessellation_part_mesh(
              most_segments, sb_domain,
              corners == 1   ? microsoft::D3D11_SB_TESSELLATOR_OUTPUT_POINT
              : corners == 2 ? microsoft::D3D11_SB_TESSELLATOR_OUTPUT_LINE
                             : microsoft::D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW
          );
          tess_record record;
          int *data = (int *)&record;
          int parts = sides == 4 ? write_patch_quad(data, corners, partitioning, f[4], f[5], f[0], f[1], f[2], f[3], templates)
                      : sides == 3 ? write_patch_triangle(data, corners, partitioning, f[4], f[0], f[1], f[2], templates)
                                   : write_patch_isoline(data, corners, partitioning, f[0], f[1], templates);
          if (parts > room)
            fail("parts", f, parts, room);
          std::vector<Primitive> made;
          for (int index = 0; index < parts; index++) {
            tess_part part;
            auto kept = (int *)&part;
            int count = take_part(data, sides, index, corners, templates, kept);
            if (count <= 0 || uint32_t(count) > mesh_size.vertices || uint32_t(part.primitives) > mesh_size.primitives) {
              fail("a part's vertices", f, count, mesh_size.vertices);
              break;
            }
            std::vector<Corner> at;
            std::vector<uint> behind;
            for (int v = 0; v < count; v++) {
              at.push_back(corner(get_part_point(kept, sides, v, templates)));
              behind.push_back(((at[v][0] * 2654435761u) ^ (at[v][1] * 40503u)) >> 29);
            }
            metal::recorder lanes;
            for (int lane = 0; lane < 32; lane++)
              generate_part(kept, sides, lane, 0, Mesh{&lanes}, 0, templates, behind.data());
            if (lanes.indices.size() != lanes.primitives * corners) {
              fail("indices", f, lanes.indices.size(), lanes.primitives * corners);
              break;
            }
            for (uint n = 0; n < lanes.primitives; n++) {
              Primitive p{};
              uint all_behind = ~0u;
              for (int c = 0; c < corners; c++) {
                uint vertex = lanes.indices[n * corners + c];
                if (vertex >= at.size()) {
                  fail("a corner past the part's vertices", f, vertex, at.size());
                  vertex = 0;
                }
                p[c] = at[vertex];
                all_behind &= behind[vertex];
              }
              if (lanes.culled[n] != (all_behind != 0))
                fail("a primitive culled", f, lanes.culled[n], all_behind != 0);
              made.push_back(primitive(p, corners));
            }
            vertices += count;
          }
          std::sort(made.begin(), made.end());
          auto want = expected(domain, partitioning, f, corners);
          if (made != want)
            fail(corners == 1 ? "points" : corners == 2 ? "lines" : "triangles", f, made.size(), want.size());
          primitives += made.size();
          whole += parts == 1;
          patches++;
        }
      }
    }
  if (failures) {
    printf("failed: %u wrong\n", failures);
    return 1;
  }
  printf("passed: %zu primitives of %zu patches as the reference's, %zu patches one part; %.2f vertices a primitive; %zu KB "
         "of templates\n",
         primitives, patches, whole, double(vertices) / primitives, words.size() * 4 / 1024);
  return 0;
}
