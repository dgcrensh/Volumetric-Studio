#pragma once

// Sparse tiled sampling (decision 0046).
//
// A procedural volume's field is sampled on one lattice over the
// boundary's box (a GridSpec, grid point (i, j, k) at origin + (i, j, k) *
// cell, as for dense grids), but samples are stored only where the
// surface may be. The lattice's cubes are divided into tiles of
// kTileCubes a side; before anything is sampled, each tile is classified
// from bounds on the field over its box (FieldExpr::bound()), clipped by
// the boundary's distance as mesh_contents() clips it:
//
//   Outside  every sample of the tile's closed box is >= 0 (outside), so
//            none of its cubes is crossed;
//   Inside   every sample is < 0 (never a tile on the lattice's edge,
//            where surface nets closes the region against the padding);
//   Stored   it may be crossed: every sample it owns is evaluated;
//   Halo     Outside or Inside, but a stored tile below it (on any axis)
//            reads the samples on its lower faces, so those are evaluated.
//
// Tile t owns samples [16t, 16t + 16) on each axis, the last tile also
// the lattice's last sample; its closed box runs to the next tile's first
// sample. A cube lies in exactly one tile's closed box, so a cube of a
// one-sided tile can't be crossed, and the cubes of stored tiles see every
// corner they need. Surface nets over the stored tiles (mesher.hpp) is
// therefore the dense grid's mesh, bit for bit: the same cubes in the same
// order, skipping only cubes that make nothing.
//
// Everything here depends only on the field, the lattice and the
// boundary, never on threads: values are computed per sample from the
// sample's global index, as sample() computes them.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "vs/core/diagnostic.hpp"
#include "vs/core/hash.hpp"
#include "vs/eval/cancel.hpp"
#include "vs/eval/thread_pool.hpp"
#include "vs/proc/distance.hpp"
#include "vs/proc/field.hpp"

namespace vs::proc {

// Cubes along each side of a tile.
inline constexpr std::uint32_t kTileCubes = 16;
// The most points a lattice may have (about 4,096 a side): what tile
// classification and 64-bit cube keys can take. Stored samples are
// limited separately (TileOptions::max_samples).
inline constexpr std::size_t kMaxLatticePoints = std::size_t{1} << 36;

// The lattice covering `box` with points `cell` apart, as grid_covering()
// makes it, refused (proc.sample.too_large) only past kMaxLatticePoints.
core::Result<GridSpec> lattice_covering(const dbox3& box, double cell);

enum class TileState : std::uint8_t { Outside, Inside, Stored, Halo };

struct TileLayout {
  static constexpr std::uint64_t kNoValues = ~std::uint64_t{0};

  GridSpec grid;
  std::array<std::uint32_t, 3> tiles{};  // tiles along each axis (at least 1)
  std::vector<TileState> state;           // per tile, x fastest
  std::vector<std::uint64_t> first;       // per tile: its first value, or kNoValues
  std::size_t values = 0;                 // values stored
  std::size_t evaluated = 0;              // samples evaluated: stored tiles', halo faces
  std::size_t stored_tiles = 0;

  [[nodiscard]] std::uint32_t points(std::size_t axis) const {
    return axis == 0 ? grid.nx : axis == 1 ? grid.ny : grid.nz;
  }
  [[nodiscard]] std::uint32_t tile_of(std::size_t axis, std::uint32_t i) const {
    const std::uint32_t t = i / kTileCubes;
    return t < tiles[axis] ? t : tiles[axis] - 1;
  }
  // The samples tile t owns along an axis: [begin, end).
  [[nodiscard]] std::uint32_t begin(std::uint32_t t) const { return t * kTileCubes; }
  [[nodiscard]] std::uint32_t end(std::size_t axis, std::uint32_t t) const {
    return t + 1 == tiles[axis] ? points(axis) : (t + 1) * kTileCubes;
  }
  [[nodiscard]] std::size_t tile_index(std::uint32_t tx, std::uint32_t ty, std::uint32_t tz) const {
    return (static_cast<std::size_t>(tz) * tiles[1] + ty) * tiles[0] + tx;
  }
  // Where sample (i, j, k) is stored, or kNoValues. A stored tile's
  // values run x fastest over its owned box; a halo tile's are its lower
  // faces only: z at its start, then y at its start, then x at its start.
  [[nodiscard]] std::uint64_t slot(std::uint32_t i, std::uint32_t j, std::uint32_t k) const {
    const std::uint32_t tx = tile_of(0, i), ty = tile_of(1, j), tz = tile_of(2, k);
    const std::size_t t = tile_index(tx, ty, tz);
    std::uint64_t f = first[t];
    if (f == kNoValues) return kNoValues;
    const std::uint64_t dx = end(0, tx) - begin(tx);
    const std::uint64_t dy = end(1, ty) - begin(ty);
    const std::uint64_t li = i - begin(tx), lj = j - begin(ty), lk = k - begin(tz);
    if (state[t] != TileState::Halo) return f + (lk * dy + lj) * dx + li;
    if (lk == 0) return f + lj * dx + li;
    f += dx * dy;
    if (lj == 0) return f + (lk - 1) * dx + li;
    f += dx * (end(2, tz) - begin(tz) - 1);
    if (li == 0) return f + (lk - 1) * (dy - 1) + (lj - 1);
    return kNoValues;
  }
  // Whether sample (i, j, k) was evaluated.
  [[nodiscard]] bool evaluated_at(std::uint32_t i, std::uint32_t j, std::uint32_t k) const;
};

void hash_append(Hasher& h, const TileLayout& layout);

// Calls fn(i, j, k, slot) for each sample tile t holds (none for a
// one-sided tile; a halo's lower faces), x fastest.
template <typename Fn>
void each_evaluated(const TileLayout& l, std::size_t t, const Fn& fn) {
  if (l.first[t] == TileLayout::kNoValues) return;
  const auto tx = static_cast<std::uint32_t>(t % l.tiles[0]);
  const auto ty = static_cast<std::uint32_t>((t / l.tiles[0]) % l.tiles[1]);
  const auto tz = static_cast<std::uint32_t>(t / (static_cast<std::size_t>(l.tiles[0]) * l.tiles[1]));
  const bool halo = l.state[t] == TileState::Halo;
  const std::uint32_t x0 = l.begin(tx), y0 = l.begin(ty), z0 = l.begin(tz);
  for (std::uint32_t k = z0; k < l.end(2, tz); ++k) {
    for (std::uint32_t j = y0; j < l.end(1, ty); ++j) {
      for (std::uint32_t i = x0; i < l.end(0, tx); ++i) {
        if (halo && i != x0 && j != y0 && k != z0) continue;
        fn(i, j, k, l.slot(i, j, k));
      }
    }
  }
}

// A field's samples on the stored tiles and halo faces of a layout.
struct TiledSamples {
  std::shared_ptr<const TileLayout> layout;
  std::vector<float> values;  // layout->values of them, tile by tile

  [[nodiscard]] const GridSpec& grid() const { return layout->grid; }
  [[nodiscard]] bool has(std::uint32_t i, std::uint32_t j, std::uint32_t k) const {
    return layout != nullptr && layout->evaluated_at(i, j, k);
  }
  // Only where has() is true.
  [[nodiscard]] float at(std::uint32_t i, std::uint32_t j, std::uint32_t k) const {
    return values[layout->slot(i, j, k)];
  }
  [[nodiscard]] bool empty() const { return layout == nullptr; }
  [[nodiscard]] Hash256 hash() const;
  [[nodiscard]] std::size_t memory_bytes() const;
};

struct TileOptions {
  // The clip mesh_contents() applies: max(field, boundary distance +
  // inset). Null for a field meshed as it is (convert.field_to_mesh).
  const TriangleDistance* boundary = nullptr;
  double inset = 0.0;
  // The most values a layout may store (proc.sample.too_large past it).
  std::size_t max_samples = kMaxGridSamples;
};

// Classifies the tiles of `lattice` for `field` (on `pool` when given).
// Fails with proc.sample.too_large when the stored values would pass
// options.max_samples. Null (and no error) when cancelled.
core::Result<std::shared_ptr<const TileLayout>> classify_tiles(
    const FieldExpr& field, const GridSpec& lattice, const TileOptions& options = {},
    eval::ThreadPool* pool = nullptr, const eval::CancellationToken* cancel = nullptr);

// Samples `field` on the layout's stored and halo tiles, each value as
// sample() computes it. A cancelled token stops early; the result is then
// incomplete and `cancelled` (when given) is set.
TiledSamples sample_tiles(const FieldExpr& field, std::shared_ptr<const TileLayout> layout,
                          eval::ThreadPool* pool = nullptr,
                          const eval::CancellationToken* cancel = nullptr, bool* cancelled = nullptr);

// The values a layout keeps, copied from the dense grid's samples (the
// same lattice): what sample_tiles() would give, when a backend sampled
// the whole grid instead.
TiledSamples from_dense(const SampledField& dense, std::shared_ptr<const TileLayout> layout);

// Every tile stored: the dense grid's values in tiles (tests compare the
// two paths with it).
std::shared_ptr<const TileLayout> dense_layout(const GridSpec& grid);
TiledSamples to_tiles(const SampledField& dense);

}  // namespace vs::proc
