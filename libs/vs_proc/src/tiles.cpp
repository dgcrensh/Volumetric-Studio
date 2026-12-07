#include "vs/proc/tiles.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <span>
#include <utility>

#include <fmt/format.h>

namespace vs::proc {

using core::Diagnostic;

namespace {

bool stopped(const eval::CancellationToken* cancel) { return cancel != nullptr && cancel->cancelled(); }

// Runs task(i) for i in [0, n) in chunks of `chunk`, on the pool when given.
template <typename Task>
void chunked(eval::ThreadPool* pool, std::size_t n, std::size_t chunk, const Task& task,
             const eval::CancellationToken* cancel) {
  const std::size_t chunks = (n + chunk - 1) / chunk;
  const auto body = [&](std::size_t c) {
    if (stopped(cancel)) return;
    const std::size_t end = std::min(n, (c + 1) * chunk);
    for (std::size_t i = c * chunk; i < end; ++i) task(i);
  };
  if (pool != nullptr && pool->size() > 1 && chunks > 1) {
    pool->run(chunks, body);
  } else {
    for (std::size_t c = 0; c < chunks; ++c) body(c);
  }
}

std::uint32_t tiles_along(std::uint32_t points) {
  if (points <= 1) return 1;
  return (points - 1 + kTileCubes - 1) / kTileCubes;
}

// A layout for `grid` with no tiles classified yet.
TileLayout empty_layout(const GridSpec& grid) {
  TileLayout l;
  l.grid = grid;
  l.tiles = {tiles_along(grid.nx), tiles_along(grid.ny), tiles_along(grid.nz)};
  const std::size_t n = static_cast<std::size_t>(l.tiles[0]) * l.tiles[1] * l.tiles[2];
  l.state.assign(n, TileState::Stored);
  l.first.assign(n, TileLayout::kNoValues);
  return l;
}

std::array<std::uint32_t, 3> tile_xyz(const TileLayout& l, std::size_t t) {
  return {static_cast<std::uint32_t>(t % l.tiles[0]),
          static_cast<std::uint32_t>((t / l.tiles[0]) % l.tiles[1]),
          static_cast<std::uint32_t>(t / (static_cast<std::size_t>(l.tiles[0]) * l.tiles[1]))};
}

std::size_t block_size(const TileLayout& l, const std::array<std::uint32_t, 3>& t) {
  std::size_t s = 1;
  for (std::size_t a = 0; a < 3; ++a) s *= l.end(a, t[a]) - l.begin(t[a]);
  return s;
}

// Gives stored and halo tiles their blocks, in tile order.
void place_blocks(TileLayout& l) {
  std::size_t at = 0;
  std::size_t evaluated = 0;
  l.stored_tiles = 0;
  for (std::size_t t = 0; t < l.state.size(); ++t) {
    const TileState s = l.state[t];
    if (s != TileState::Stored && s != TileState::Halo) {
      l.first[t] = TileLayout::kNoValues;
      continue;
    }
    const auto xyz = tile_xyz(l, t);
    std::size_t size = block_size(l, xyz);
    if (s == TileState::Stored) {
      ++l.stored_tiles;
    } else {
      // The lower faces: every sample but those with no coordinate at the
      // tile's start.
      std::size_t inner = 1;
      for (std::size_t a = 0; a < 3; ++a) inner *= l.end(a, xyz[a]) - l.begin(xyz[a]) - 1;
      size -= inner;
    }
    l.first[t] = at;
    at += size;
    evaluated += size;
  }
  l.values = at;
  l.evaluated = evaluated;
}

}  // namespace

core::Result<GridSpec> lattice_covering(const dbox3& box, double cell) {
  if (box.is_empty()) {
    return Diagnostic::error("proc.sample.empty", "There's no box to sample: it's empty");
  }
  const dvec3 size = box.size();
  if (cell == 0.0) cell = std::max(size.x, std::max(size.y, size.z)) / 64.0;
  if (!(cell > 0.0) || !std::isfinite(cell)) {
    return Diagnostic::error("proc.sample.empty",
                             fmt::format("A grid cell of {} mm can't sample anything", cell));
  }
  const auto count = [&](double extent) { return std::ceil(extent / cell) + 1.0; };
  const double nx = count(size.x);
  const double ny = count(size.y);
  const double nz = count(size.z);
  if (nx * ny * nz > static_cast<double>(kMaxLatticePoints)) {
    return Diagnostic::error(
        "proc.sample.too_large",
        fmt::format("A {} mm cell over this box makes a lattice of {:.0f} points, more than the {} "
                    "allowed; use a larger cell",
                    cell, nx * ny * nz, kMaxLatticePoints));
  }
  GridSpec g;
  g.origin = box.min;
  g.cell = cell;
  g.nx = static_cast<std::uint32_t>(nx);
  g.ny = static_cast<std::uint32_t>(ny);
  g.nz = static_cast<std::uint32_t>(nz);
  return g;
}

bool TileLayout::evaluated_at(std::uint32_t i, std::uint32_t j, std::uint32_t k) const {
  const std::uint32_t tx = tile_of(0, i), ty = tile_of(1, j), tz = tile_of(2, k);
  const TileState s = state[tile_index(tx, ty, tz)];
  if (s == TileState::Stored) return true;
  if (s != TileState::Halo) return false;
  return i == begin(tx) || j == begin(ty) || k == begin(tz);
}

void hash_append(Hasher& h, const TileLayout& l) {
  h.add(std::string_view("vstudio.proc.tiles"));
  h.add(l.grid);
  h.add(static_cast<std::uint64_t>(kTileCubes));
  h.add(static_cast<std::uint64_t>(l.state.size()));
  std::vector<std::byte> bytes(l.state.size());
  for (std::size_t t = 0; t < l.state.size(); ++t) bytes[t] = static_cast<std::byte>(l.state[t]);
  h.add_bytes(std::span<const std::byte>(bytes.data(), bytes.size()));
}

Hash256 TiledSamples::hash() const {
  Hasher h;
  h.add(std::string_view("vstudio.proc.tiled_samples"));
  h.add(layout != nullptr);
  if (layout == nullptr) return h.finalize();
  hash_append(h, *layout);
  h.add(static_cast<std::uint64_t>(values.size()));
  // As SampledField::hash(): canonical bits, handed over in blocks.
  std::array<std::byte, 16384> block;
  std::size_t used = 0;
  for (const float v : values) {
    const std::uint32_t bits = core::canonical_bits(v);
    for (int b = 0; b < 4; ++b) block[used++] = static_cast<std::byte>((bits >> (8 * b)) & 0xffu);
    if (used == block.size()) {
      h.add_bytes(std::span<const std::byte>(block.data(), used));
      used = 0;
    }
  }
  if (used > 0) h.add_bytes(std::span<const std::byte>(block.data(), used));
  return h.finalize();
}

std::size_t TiledSamples::memory_bytes() const {
  std::size_t bytes = values.capacity() * sizeof(float);
  if (layout != nullptr) {
    bytes += sizeof(TileLayout) + layout->state.capacity() * sizeof(TileState) +
             layout->first.capacity() * sizeof(std::uint64_t);
  }
  return bytes;
}

core::Result<std::shared_ptr<const TileLayout>> classify_tiles(const FieldExpr& field,
                                                               const GridSpec& lattice,
                                                               const TileOptions& options,
                                                               eval::ThreadPool* pool,
                                                               const eval::CancellationToken* cancel) {
  if (lattice.size() == 0) {
    return Diagnostic::error("proc.sample.empty", "There's no lattice to sample: it's empty");
  }
  auto layout = std::make_shared<TileLayout>(empty_layout(lattice));
  TileLayout& l = *layout;
  const std::size_t count = l.state.size();

  // 1. Each tile from bounds over its closed box.
  chunked(pool, count, 256, [&](std::size_t t) {
    const auto xyz = tile_xyz(l, t);
    std::array<std::uint32_t, 3> lo{}, hi{};
    bool edge = false;
    for (std::size_t a = 0; a < 3; ++a) {
      lo[a] = l.begin(xyz[a]);
      hi[a] = std::min(l.end(a, xyz[a]), l.points(a) - 1);
      if (xyz[a] == 0 || xyz[a] + 1 == l.tiles[a]) edge = true;
    }
    const dbox3 box = dbox3::from_min_max(lattice.point(lo[0], lo[1], lo[2]),
                                          lattice.point(hi[0], hi[1], hi[2]));
    FieldBound b = field.bound(box);
    if (options.boundary != nullptr) {
      const double r = 0.5 * length(box.max - box.min);
      const double d = options.boundary->signed_distance(box.center()) + options.inset;
      if (std::isnan(d)) {
        b = {};
      } else {
        b = {std::max(b.lo, d - r), std::max(b.hi, d + r)};
      }
    }
    // A sample's class is that of float(value): >= 0 outside, < 0 inside.
    // The slack covers the rounding of the bounds' own arithmetic.
    const auto slack = [](double v) {
      return 1e-6 + 1e-9 * (std::isfinite(v) ? std::abs(v) : 0.0);
    };
    TileState s = TileState::Stored;
    if (!std::isnan(b.lo) && b.lo - slack(b.lo) > 0.0) {
      s = TileState::Outside;
    } else if (!std::isnan(b.hi) && b.hi + slack(b.hi) < 0.0 && !edge) {
      s = TileState::Inside;
    }
    l.state[t] = s;
  }, cancel);
  if (stopped(cancel)) return std::shared_ptr<const TileLayout>();

  // 2. Halos: one-sided tiles whose lower faces a stored tile reads.
  std::vector<std::uint8_t> halo(count, 0);
  chunked(pool, count, 1024, [&](std::size_t t) {
    if (l.state[t] == TileState::Stored) return;
    const auto xyz = tile_xyz(l, t);
    for (std::uint32_t e = 1; e < 8; ++e) {
      std::array<std::uint32_t, 3> n = xyz;
      bool ok = true;
      for (std::size_t a = 0; a < 3; ++a) {
        if (((e >> a) & 1u) == 0) continue;
        if (n[a] == 0) ok = false;
        else --n[a];
      }
      if (ok && l.state[l.tile_index(n[0], n[1], n[2])] == TileState::Stored) {
        halo[t] = 1;
        return;
      }
    }
  }, cancel);
  if (stopped(cancel)) return std::shared_ptr<const TileLayout>();
  for (std::size_t t = 0; t < count; ++t) {
    if (halo[t] != 0) l.state[t] = TileState::Halo;
  }

  place_blocks(l);
  if (l.values > options.max_samples) {
    return Diagnostic::error(
        "proc.sample.too_large",
        fmt::format("A {} mm cell needs {} samples where these contents can be, more than the {} "
                    "allowed; use a larger cell",
                    lattice.cell, l.values, options.max_samples));
  }
  return std::shared_ptr<const TileLayout>(std::move(layout));
}

TiledSamples sample_tiles(const FieldExpr& field, std::shared_ptr<const TileLayout> layout,
                          eval::ThreadPool* pool, const eval::CancellationToken* cancel,
                          bool* cancelled) {
  TiledSamples out;
  out.layout = std::move(layout);
  const TileLayout& l = *out.layout;
  out.values.assign(l.values, 0.0f);
  std::vector<std::size_t> blocks;
  for (std::size_t t = 0; t < l.state.size(); ++t) {
    if (l.first[t] != TileLayout::kNoValues) blocks.push_back(t);
  }
  std::atomic<bool> halted{false};
  const auto block = [&](std::size_t b) {
    if (stopped(cancel)) {
      halted = true;
      return;
    }
    each_evaluated(l, blocks[b], [&](std::uint32_t i, std::uint32_t j, std::uint32_t k, std::uint64_t at) {
      out.values[at] = static_cast<float>(field.eval(l.grid.point(i, j, k)));
    });
  };
  if (pool != nullptr && pool->size() > 1) {
    pool->run(blocks.size(), block);
  } else {
    for (std::size_t b = 0; b < blocks.size(); ++b) block(b);
  }
  if (cancelled != nullptr) *cancelled = halted.load() || stopped(cancel);
  return out;
}

TiledSamples from_dense(const SampledField& dense, std::shared_ptr<const TileLayout> layout) {
  TiledSamples out;
  out.layout = std::move(layout);
  const TileLayout& l = *out.layout;
  out.values.assign(l.values, 0.0f);
  for (std::size_t t = 0; t < l.state.size(); ++t) {
    each_evaluated(l, t, [&](std::uint32_t i, std::uint32_t j, std::uint32_t k, std::uint64_t at) {
      out.values[at] = dense.at(i, j, k);
    });
  }
  return out;
}

std::shared_ptr<const TileLayout> dense_layout(const GridSpec& grid) {
  auto l = std::make_shared<TileLayout>(empty_layout(grid));
  place_blocks(*l);
  return l;
}

TiledSamples to_tiles(const SampledField& dense) {
  TiledSamples out;
  out.layout = dense_layout(dense.grid);
  const TileLayout& l = *out.layout;
  out.values.resize(l.values);
  for (std::uint32_t k = 0; k < dense.grid.nz; ++k) {
    for (std::uint32_t j = 0; j < dense.grid.ny; ++j) {
      for (std::uint32_t i = 0; i < dense.grid.nx; ++i) out.values[l.slot(i, j, k)] = dense.at(i, j, k);
    }
  }
  return out;
}

}  // namespace vs::proc
