#include "vs/proc/field.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <numbers>
#include <span>
#include <utility>

#include <fmt/format.h>

#include "vs/core/transform.hpp"
#include "vs/proc/field_layout.hpp"

namespace vs::proc {

using core::Diagnostic;

namespace {

dvec3 vec_at(const std::vector<double>& n, std::size_t i) { return {n[i], n[i + 1], n[i + 2]}; }
void put_vec(std::vector<double>& n, std::size_t i, const dvec3& v) {
  n[i] = v.x;
  n[i + 1] = v.y;
  n[i + 2] = v.z;
}

Field make(FieldOp op, std::vector<double> numbers, std::vector<Field> children = {},
           std::shared_ptr<const TriangleDistance> mesh = nullptr) {
  return std::make_shared<const FieldExpr>(op, std::move(numbers), std::move(children),
                                           std::move(mesh));
}

double box_sdf(const dvec3& p, const dvec3& centre, const dvec3& half) {
  const dvec3 q{std::abs(p.x - centre.x) - half.x, std::abs(p.y - centre.y) - half.y,
                std::abs(p.z - centre.z) - half.z};
  const dvec3 outside{std::max(q.x, 0.0), std::max(q.y, 0.0), std::max(q.z, 0.0)};
  return length(outside) + std::min(std::max(q.x, std::max(q.y, q.z)), 0.0);
}

// Distance from p to the segment ab.
double segment_distance(const dvec3& p, const dvec3& a, const dvec3& b) {
  const dvec3 ab = b - a;
  const dvec3 ap = p - a;
  const double t = std::clamp(dot(ap, ab) / dot(ab, ab), 0.0, 1.0);
  return length(ap - ab * t);
}

struct Strut {
  dvec3 a, b;
};

std::vector<Strut> unit_struts(LatticeCell kind) {
  std::vector<Strut> out;
  const auto add = [&](dvec3 a, dvec3 b) { out.push_back({a, b}); };
  switch (kind) {
    case LatticeCell::Cubic:
      for (int u = 0; u <= 1; ++u) {
        for (int v = 0; v <= 1; ++v) {
          const double du = static_cast<double>(u), dv = static_cast<double>(v);
          add({0, du, dv}, {1, du, dv});
          add({du, 0, dv}, {du, 1, dv});
          add({du, dv, 0}, {du, dv, 1});
        }
      }
      break;
    case LatticeCell::Bcc:
      add({0, 0, 0}, {1, 1, 1});
      add({1, 0, 0}, {0, 1, 1});
      add({0, 1, 0}, {1, 0, 1});
      add({0, 0, 1}, {1, 1, 0});
      break;
    case LatticeCell::Octet: {
      // Face diagonals: two on each face.
      for (int axis = 0; axis < 3; ++axis) {
        for (int side = 0; side <= 1; ++side) {
          const auto pt = [&](double a, double b) {
            dvec3 q{};
            const double c = static_cast<double>(side);
            if (axis == 0) q = {c, a, b};
            if (axis == 1) q = {a, c, b};
            if (axis == 2) q = {a, b, c};
            return q;
          };
          add(pt(0, 0), pt(1, 1));
          add(pt(1, 0), pt(0, 1));
        }
      }
      // The octahedron: each face centre to the four centres beside it.
      const dvec3 centres[6] = {{0, 0.5, 0.5}, {1, 0.5, 0.5}, {0.5, 0, 0.5},
                                {0.5, 1, 0.5}, {0.5, 0.5, 0}, {0.5, 0.5, 1}};
      for (int i = 0; i < 6; ++i) {
        for (int j = i + 1; j < 6; ++j) {
          if (i / 2 == j / 2) continue;  // opposite faces
          add(centres[i], centres[j]);
        }
      }
      break;
    }
  }
  return out;
}

const std::vector<Strut>& struts(LatticeCell kind) {
  static const std::vector<Strut> cubic = unit_struts(LatticeCell::Cubic);
  static const std::vector<Strut> bcc = unit_struts(LatticeCell::Bcc);
  static const std::vector<Strut> octet = unit_struts(LatticeCell::Octet);
  switch (kind) {
    case LatticeCell::Cubic: return cubic;
    case LatticeCell::Bcc: return bcc;
    case LatticeCell::Octet: return octet;
  }
  return cubic;
}

// The point's position in its cell, in cell units ([0, 1) on each axis).
dvec3 in_cell(const dvec3& p, const dvec3& origin, double cell) {
  const dvec3 u = (p - origin) * (1.0 / cell);
  return {u.x - std::floor(u.x), u.y - std::floor(u.y), u.z - std::floor(u.z)};
}

double lattice_distance(LatticeCell kind, const dvec3& p, const dvec3& origin, double cell) {
  const dvec3 q = in_cell(p, origin, cell);
  double best = std::numeric_limits<double>::infinity();
  for (const Strut& s : struts(kind)) best = std::min(best, segment_distance(q, s.a, s.b));
  return best * cell;
}

// |f| / |grad f| for the surface at p, in mm.
double tpms_distance(TpmsSurface kind, const dvec3& p, const dvec3& origin, double cell) {
  const double w = 2.0 * std::numbers::pi / cell;
  const dvec3 x = (p - origin) * w;
  const double sx = sin_det(x.x), cx = cos_det(x.x);
  const double sy = sin_det(x.y), cy = cos_det(x.y);
  const double sz = sin_det(x.z), cz = cos_det(x.z);
  double f = 0.0;
  dvec3 g{};
  switch (kind) {
    case TpmsSurface::Gyroid:
      f = sx * cy + sy * cz + sz * cx;
      g = {cx * cy - sz * sx, cy * cz - sx * sy, cz * cx - sy * sz};
      break;
    case TpmsSurface::SchwarzP:
      f = cx + cy + cz;
      g = {-sx, -sy, -sz};
      break;
    case TpmsSurface::Diamond:
      f = sx * sy * sz + sx * cy * cz + cx * sy * cz + cx * cy * sz;
      g = {cx * sy * sz + cx * cy * cz - sx * sy * cz - sx * cy * sz,
           sx * cy * sz - sx * sy * cz + cx * cy * cz - cx * sy * sz,
           sx * sy * cz - sx * cy * sz - cx * sy * sz + cx * cy * cz};
      break;
  }
  // Away from the surface the gradient can vanish (at the surface's
  // critical points); a floor keeps the estimate finite there.
  const double grad = std::max(length(g), 0.1);
  return std::abs(f) / (w * grad);
}

}  // namespace

// --- deterministic trigonometry ------------------------------------------------------

namespace {

// pi/2 in three parts (fdlibm): k * part1 is exact for |k| < 2^20.
constexpr double kPio2Part1 = 1.57079632673412561417e+00;
constexpr double kPio2Part2 = 6.07710050630396597660e-11;
constexpr double kPio2Part3 = 2.02226624871116645580e-21;
constexpr double kTwoOverPi = 6.36619772367581382433e-01;

double kernel_sin(double x) {
  constexpr double S1 = -1.66666666666666324348e-01, S2 = 8.33333333332248946124e-03,
                   S3 = -1.98412698298579493134e-04, S4 = 2.75573137070700676789e-06,
                   S5 = -2.50507602534068634195e-08, S6 = 1.58969099521155010221e-10;
  const double z = x * x;
  return x + x * z * (S1 + z * (S2 + z * (S3 + z * (S4 + z * (S5 + z * S6)))));
}

double kernel_cos(double x) {
  constexpr double C1 = 4.16666666666666019037e-02, C2 = -1.38888888888741095749e-03,
                   C3 = 2.48015872894767294178e-05, C4 = -2.75573143513906633035e-07,
                   C5 = 2.08757232129817482790e-09, C6 = -1.13596475577881948265e-11;
  const double z = x * x;
  return 1.0 - 0.5 * z + z * z * (C1 + z * (C2 + z * (C3 + z * (C4 + z * (C5 + z * C6)))));
}

// x = k pi/2 + r, |r| <= pi/4; returns r and k mod 4.
double reduce(double x, int& quadrant) {
  const double k = std::floor(x * kTwoOverPi + 0.5);
  const double r = ((x - k * kPio2Part1) - k * kPio2Part2) - k * kPio2Part3;
  const double m = k - 4.0 * std::floor(k * 0.25);
  quadrant = static_cast<int>(m);
  return r;
}

}  // namespace

double sin_det(double x) {
  if (!std::isfinite(x)) return std::numeric_limits<double>::quiet_NaN();
  int q = 0;
  const double r = reduce(x, q);
  switch (q) {
    case 0: return kernel_sin(r);
    case 1: return kernel_cos(r);
    case 2: return -kernel_sin(r);
    default: return -kernel_cos(r);
  }
}

double cos_det(double x) {
  if (!std::isfinite(x)) return std::numeric_limits<double>::quiet_NaN();
  int q = 0;
  const double r = reduce(x, q);
  switch (q) {
    case 0: return kernel_cos(r);
    case 1: return -kernel_sin(r);
    case 2: return -kernel_cos(r);
    default: return kernel_sin(r);
  }
}

namespace {

// fdlibm's s_atan.c: atan(x) for x >= 0, finite.
double atan_nonnegative(double x) {
  static constexpr double kAtanHi[] = {4.63647609000806093515e-01, 7.85398163397448278999e-01,
                                       9.82793723247329054082e-01, 1.57079632679489655800e+00};
  static constexpr double kAtanLo[] = {2.26987774529616870924e-17, 3.06161699786838301793e-17,
                                       1.39033110312309984516e-17, 6.12323399573676603587e-17};
  static constexpr double kAT[] = {
      3.33333333333329318027e-01,  -1.99999999998764832476e-01, 1.42857142725034663711e-01,
      -1.11111104054623557880e-01, 9.09088713343650656196e-02,  -7.69187620504482999495e-02,
      6.66107313738753120669e-02,  -5.83357013379057348645e-02, 4.97687799461593236017e-02,
      -3.65315727442169155270e-02, 1.62858201153657823623e-02};
  if (x >= 7.37869762948382064640e+19) return kAtanHi[3] + kAtanLo[3];  // 2^66
  int id = -1;
  if (x < 0.4375) {
    if (x < 7.45058059692382812500e-09) return x;  // 2^-27
  } else if (x < 1.1875) {
    if (x < 0.6875) {
      id = 0;
      x = (2.0 * x - 1.0) / (2.0 + x);
    } else {
      id = 1;
      x = (x - 1.0) / (x + 1.0);
    }
  } else if (x < 2.4375) {
    id = 2;
    x = (x - 1.5) / (1.0 + 1.5 * x);
  } else {
    id = 3;
    x = -1.0 / x;
  }
  const double z = x * x;
  const double w = z * z;
  const double s1 = z * (kAT[0] + w * (kAT[2] + w * (kAT[4] + w * (kAT[6] + w * (kAT[8] + w * kAT[10])))));
  const double s2 = w * (kAT[1] + w * (kAT[3] + w * (kAT[5] + w * (kAT[7] + w * kAT[9]))));
  if (id < 0) return x - x * (s1 + s2);
  return kAtanHi[id] - ((x * (s1 + s2) - kAtanLo[id]) - x);
}

constexpr double kPiHi = 3.1415926535897931160e+00;
constexpr double kPiLo = 1.2246467991473531772e-16;
constexpr double kPio2Hi = 1.5707963267948965580e+00;
constexpr double kPio2Lo = 6.1232339957367658860e-17;

// --- Voronoi walls (decision 0042) ----------------------------------------------------
//
// vs_gpu's glsl.cpp spells the same search out in GLSL; change both.

// Along one axis: the distance from coordinate `x` to the nearest cell
// `r` cells from cell `c` (of `n`, `cell` wide from `lo`), or -1 when
// neither cell c - r nor c + r exists.
double voronoi_reach(double x, double lo, double cell, std::int64_t n, std::int64_t c, std::int64_t r) {
  double best = -1.0;
  if (c + r < n) {
    const double face = lo + static_cast<double>(c + r) * cell;  // the cell's low face
    best = std::max(0.0, face - x);
  }
  if (c - r >= 0) {
    const double face = lo + static_cast<double>(c - r + 1) * cell;  // its high face
    const double d = std::max(0.0, x - face);
    if (best < 0.0 || d < best) best = d;
  }
  return best;
}

// A lower bound on the squared distance from p to any seed in the cells
// exactly r cells (Chebyshev) from `c`, or -1 when there are none.
double voronoi_shell_bound(const double* n, const dvec3& p, const std::int64_t* dims,
                           const std::int64_t* c, std::int64_t r) {
  namespace L = field_layout;
  const double cell = n[L::kVoronoiCell];
  const double pk[3] = {p.x, p.y, p.z};
  double base = 0.0;
  double gap2[3];
  for (std::size_t k = 0; k < 3; ++k) {
    const double g = voronoi_reach(pk[k], n[L::kVoronoiOrigin + k], cell, dims[k], c[k], 0);
    gap2[k] = g * g;
    base = base + gap2[k];
  }
  double extra = -1.0;
  for (std::size_t k = 0; k < 3; ++k) {
    const double a = voronoi_reach(pk[k], n[L::kVoronoiOrigin + k], cell, dims[k], c[k], r);
    if (a < 0.0) continue;
    const double e = a * a - gap2[k];
    if (extra < 0.0 || e < extra) extra = e;
  }
  return extra < 0.0 ? -1.0 : base + extra;
}

double voronoi_d2(const double* s, const dvec3& p) {
  const double dx = p.x - s[0];
  const double dy = p.y - s[1];
  const double dz = p.z - s[2];
  return dx * dx + dy * dy + dz * dz;
}

// Calls visit(seed index) for every seed in the cells exactly r cells
// from c, z, then y, then x ascending.
template <class Visit>
void voronoi_shell(const double* n, const std::int64_t* dims, const std::int64_t* c, std::int64_t r,
                   Visit&& visit) {
  namespace L = field_layout;
  const std::int64_t z0 = std::max<std::int64_t>(0, c[2] - r), z1 = std::min(dims[2] - 1, c[2] + r);
  const std::int64_t y0 = std::max<std::int64_t>(0, c[1] - r), y1 = std::min(dims[1] - 1, c[1] + r);
  const std::int64_t x0 = std::max<std::int64_t>(0, c[0] - r), x1 = std::min(dims[0] - 1, c[0] + r);
  for (std::int64_t z = z0; z <= z1; ++z) {
    for (std::int64_t y = y0; y <= y1; ++y) {
      const bool rim = std::abs(z - c[2]) == r || std::abs(y - c[1]) == r;
      const std::int64_t step = rim ? 1 : 2 * r;
      for (std::int64_t x = rim ? x0 : c[0] - r; x <= x1; x += step) {
        if (x < x0) continue;
        const auto cell = static_cast<std::size_t>((z * dims[1] + y) * dims[0] + x);
        const auto first = static_cast<std::size_t>(n[L::kVoronoiStarts + cell]);
        const auto last = static_cast<std::size_t>(n[L::kVoronoiStarts + cell + 1]);
        for (std::size_t s = first; s < last; ++s) visit(s);
      }
    }
  }
}

double voronoi_eval(const std::vector<double>& numbers, const dvec3& p) {
  namespace L = field_layout;
  const double* n = numbers.data();
  const double cell = n[L::kVoronoiCell];
  std::int64_t dims[3];
  std::int64_t c[3];
  const double pk[3] = {p.x, p.y, p.z};
  for (std::size_t k = 0; k < 3; ++k) {
    dims[k] = static_cast<std::int64_t>(n[L::kVoronoiDims + k]);
    const double f = std::floor((pk[k] - n[L::kVoronoiOrigin + k]) / cell);
    c[k] = static_cast<std::int64_t>(std::clamp(f, 0.0, static_cast<double>(dims[k] - 1)));
  }
  const std::size_t cells = static_cast<std::size_t>(dims[0] * dims[1] * dims[2]);
  const double* seeds = n + L::kVoronoiStarts + cells + 1;

  // The nearest seed a: the lowest index among the nearest.
  double best = std::numeric_limits<double>::infinity();
  std::size_t a = 0;
  bool found = false;
  for (std::int64_t r = 0;; ++r) {
    const double bound = voronoi_shell_bound(n, p, dims, c, r);
    if (bound < 0.0 || (found && bound > best)) break;
    voronoi_shell(n, dims, c, r, [&](std::size_t s) {
      const double d2 = voronoi_d2(seeds + 3 * s, p);
      if (!found || d2 < best || (d2 == best && s < a)) {
        best = d2;
        a = s;
        found = true;
      }
    });
  }
  const double da = std::sqrt(best);
  const double* sa = seeds + 3 * a;

  // The nearest bisector plane of a and another seed.
  double wall = std::numeric_limits<double>::infinity();
  for (std::int64_t r = 0;; ++r) {
    const double bound = voronoi_shell_bound(n, p, dims, c, r);
    if (bound < 0.0 || (std::sqrt(bound) - da) * 0.5 >= wall) break;
    voronoi_shell(n, dims, c, r, [&](std::size_t s) {
      if (s == a) return;
      const double* sb = seeds + 3 * s;
      const double ab = std::sqrt(voronoi_d2(sb, dvec3{sa[0], sa[1], sa[2]}));
      const double w = (voronoi_d2(sb, p) - best) / (2.0 * ab);
      if (w < wall) wall = w;
    });
  }
  return wall - 0.5 * n[L::kVoronoiThickness];
}

}  // namespace

double atan2_det(double y, double x) {
  if (!std::isfinite(x) || !std::isfinite(y)) return std::numeric_limits<double>::quiet_NaN();
  const double ay = std::abs(y);
  const double ax = std::abs(x);
  if (ay == 0.0 && ax == 0.0) return 0.0;
  // The first octant's angle, then reflected into the right quadrant.
  double r = ay <= ax ? atan_nonnegative(ay / ax) : (kPio2Hi - atan_nonnegative(ax / ay)) + kPio2Lo;
  if (x < 0.0) r = (kPiHi - r) + kPiLo;
  return y < 0.0 ? -r : r;
}

FieldExpr::FieldExpr(FieldOp op, std::vector<double> numbers, std::vector<Field> children,
                     std::shared_ptr<const TriangleDistance> mesh)
    : op_(op), numbers_(std::move(numbers)), children_(std::move(children)), mesh_(std::move(mesh)) {
  Hasher h;
  h.add(std::string_view("vstudio.proc.field"));
  h.add(op_);
  h.add(static_cast<std::uint64_t>(numbers_.size()));
  for (const double x : numbers_) h.add(x);
  h.add(static_cast<std::uint64_t>(children_.size()));
  for (const auto& c : children_) h.add(c->hash());
  h.add(mesh_ != nullptr);
  if (mesh_) h.add(mesh_->hash());
  hash_ = h.finalize();
}

double smooth_min(double a, double b, double radius) {
  if (!(radius > 0.0)) return std::min(a, b);
  const double h = std::clamp(0.5 + 0.5 * (b - a) / radius, 0.0, 1.0);
  return b + (a - b) * h - radius * h * (1.0 - h);
}

double smooth_max(double a, double b, double radius) { return -smooth_min(-a, -b, radius); }

double FieldExpr::eval(const dvec3& p) const {
  const auto& n = numbers_;
  switch (op_) {
    case FieldOp::Constant:
      return n[0];
    case FieldOp::Sphere:
      return length(p - vec_at(n, 0)) - n[3];
    case FieldOp::Box:
      return box_sdf(p, vec_at(n, 0), vec_at(n, 3));
    case FieldOp::Cylinder: {
      namespace L = field_layout;
      const dvec3 axis = vec_at(n, L::kCylinderAxis);
      const dvec3 d = p - vec_at(n, L::kCylinderCentre);
      const double along = dot(d, axis);
      const double radial = length(d - axis * along);
      const double qx = radial - n[L::kCylinderRadius];
      const double qy = std::abs(along) - n[L::kCylinderHalfHeight];
      const double ox = std::max(qx, 0.0);
      const double oy = std::max(qy, 0.0);
      return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0);
    }
    case FieldOp::Plane:
      return std::abs(dot(p - vec_at(n, 0), vec_at(n, 3)));
    case FieldOp::HalfSpace:
      return dot(p - vec_at(n, 0), vec_at(n, 3));
    case FieldOp::MeshSigned:
      return mesh_->signed_distance(p);
    case FieldOp::MeshUnsigned:
      return mesh_->distance(p);
    case FieldOp::Union:
      return std::min(children_[0]->eval(p), children_[1]->eval(p));
    case FieldOp::Intersection:
      return std::max(children_[0]->eval(p), children_[1]->eval(p));
    case FieldOp::Difference:
      return std::max(children_[0]->eval(p), -children_[1]->eval(p));
    case FieldOp::SmoothUnion:
      return smooth_min(children_[0]->eval(p), children_[1]->eval(p), n[0]);
    case FieldOp::SmoothIntersection:
      return smooth_max(children_[0]->eval(p), children_[1]->eval(p), n[0]);
    case FieldOp::SmoothDifference:
      return smooth_max(children_[0]->eval(p), -children_[1]->eval(p), n[0]);
    case FieldOp::Offset:
      return children_[0]->eval(p) - n[0];
    case FieldOp::Shell: {
      const double d = children_[0]->eval(p);
      return std::max(d, -d - n[0]);
    }
    case FieldOp::Negate:
      return -children_[0]->eval(p);
    case FieldOp::Abs:
      return std::abs(children_[0]->eval(p));
    case FieldOp::Add:
      return children_[0]->eval(p) + children_[1]->eval(p);
    case FieldOp::Multiply:
      return children_[0]->eval(p) * children_[1]->eval(p);
    case FieldOp::Scale:
      return children_[0]->eval(p) * n[0];
    case FieldOp::Clamp:
      return std::clamp(children_[0]->eval(p), n[0], n[1]);
    case FieldOp::Lattice:
    case FieldOp::Tpms: {
      namespace L = field_layout;
      const dvec3 origin = vec_at(n, L::kInfillOrigin);
      const double thickness =
          children_.empty() ? n[L::kInfillThickness] : std::max(children_[0]->eval(p), 0.0);
      const auto kind = static_cast<int>(n[L::kInfillKind]);
      const double cell = n[L::kInfillCell];
      const double d = op_ == FieldOp::Lattice
                           ? lattice_distance(static_cast<LatticeCell>(kind), p, origin, cell)
                           : tpms_distance(static_cast<TpmsSurface>(kind), p, origin, cell);
      return d - 0.5 * thickness;
    }
    case FieldOp::Voronoi:
      return voronoi_eval(n, p);
    case FieldOp::Instances: {
      // numbers: radius, then per copy the inverse's 3x3 (row major), the
      // frame's origin and the copy's reach (radius times its largest scale).
      namespace L = field_layout;
      static_assert(L::kInstanceInverse == 0);
      double best = std::numeric_limits<double>::infinity();
      const std::size_t copies = (n.size() - L::kInstancesFirst) / L::kInstanceStride;
      for (std::size_t c = 0; c < copies; ++c) {
        const double* m = n.data() + L::kInstancesFirst + L::kInstanceStride * c;
        const double* o = m + L::kInstanceOrigin;
        const dvec3 d{p.x - o[0], p.y - o[1], p.z - o[2]};
        const double reach = m[L::kInstanceReach];
        if (reach > 0.0 && length(d) - reach >= best) continue;
        const dvec3 local{m[0] * d.x + m[1] * d.y + m[2] * d.z,
                          m[3] * d.x + m[4] * d.y + m[5] * d.z,
                          m[6] * d.x + m[7] * d.y + m[8] * d.z};
        best = std::min(best, children_[0]->eval(local));
      }
      return best;
    }
  }
  return std::numeric_limits<double>::quiet_NaN();
}

// --- bounds (decision 0043) -------------------------------------------------------------

namespace {

// NaN anywhere (inf - inf, 0 * inf) means nothing is known.
FieldBound checked(double lo, double hi) {
  if (std::isnan(lo) || std::isnan(hi)) return {};
  return {lo, hi};
}

// A distance (1-Lipschitz) over a box: its value at the centre, plus or
// minus the half diagonal.
FieldBound lipschitz(const FieldExpr& f, const dbox3& box) {
  const double r = 0.5 * length(box.max - box.min);
  const double v = f.eval(box.center());
  return checked(v - r, v + r);
}

FieldBound smooth_min_bound(const FieldBound& a, const FieldBound& b, double radius) {
  // smooth_min is non-decreasing in each argument (its partial derivatives
  // are h and 1 - h, both in [0, 1]).
  return checked(smooth_min(a.lo, b.lo, radius), smooth_min(a.hi, b.hi, radius));
}

FieldBound negated(const FieldBound& a) { return {-a.hi, -a.lo}; }

FieldBound scaled(const FieldBound& a, double k) {
  if (k >= 0.0) return checked(a.lo * k, a.hi * k);
  return checked(a.hi * k, a.lo * k);
}

}  // namespace

FieldBound FieldExpr::bound(const dbox3& box) const {
  if (box.is_empty()) return {};
  const auto& n = numbers_;
  const auto child = [&](std::size_t i) { return children_[i]->bound(box); };
  switch (op_) {
    case FieldOp::Constant:
      return checked(n[0], n[0]);
    case FieldOp::Sphere:
    case FieldOp::Box:
    case FieldOp::Cylinder:
    case FieldOp::Plane:
    case FieldOp::HalfSpace:
    case FieldOp::MeshSigned:
    case FieldOp::MeshUnsigned:
    case FieldOp::Voronoi:
      return lipschitz(*this, box);
    case FieldOp::Union: {
      const FieldBound a = child(0), b = child(1);
      return checked(std::min(a.lo, b.lo), std::min(a.hi, b.hi));
    }
    case FieldOp::Intersection: {
      const FieldBound a = child(0), b = child(1);
      return checked(std::max(a.lo, b.lo), std::max(a.hi, b.hi));
    }
    case FieldOp::Difference: {
      const FieldBound a = child(0), b = negated(child(1));
      return checked(std::max(a.lo, b.lo), std::max(a.hi, b.hi));
    }
    case FieldOp::SmoothUnion:
      return smooth_min_bound(child(0), child(1), n[0]);
    case FieldOp::SmoothIntersection:
      return negated(smooth_min_bound(negated(child(0)), negated(child(1)), n[0]));
    case FieldOp::SmoothDifference:
      return negated(smooth_min_bound(negated(child(0)), child(1), n[0]));
    case FieldOp::Offset: {
      const FieldBound a = child(0);
      return checked(a.lo - n[0], a.hi - n[0]);
    }
    case FieldOp::Shell: {
      const FieldBound a = child(0);
      return checked(std::max(a.lo, -a.hi - n[0]), std::max(a.hi, -a.lo - n[0]));
    }
    case FieldOp::Negate:
      return negated(child(0));
    case FieldOp::Abs: {
      const FieldBound a = child(0);
      if (a.lo >= 0.0) return a;
      if (a.hi <= 0.0) return negated(a);
      return checked(0.0, std::max(-a.lo, a.hi));
    }
    case FieldOp::Add: {
      const FieldBound a = child(0), b = child(1);
      return checked(a.lo + b.lo, a.hi + b.hi);
    }
    case FieldOp::Multiply: {
      const FieldBound a = child(0), b = child(1);
      const double p[4] = {a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi};
      for (const double x : p) {
        if (std::isnan(x)) return {};
      }
      return {std::min({p[0], p[1], p[2], p[3]}), std::max({p[0], p[1], p[2], p[3]})};
    }
    case FieldOp::Scale:
      return scaled(child(0), n[0]);
    case FieldOp::Clamp: {
      const FieldBound a = child(0);
      return checked(std::clamp(a.lo, n[0], n[1]), std::clamp(a.hi, n[0], n[1]));
    }
    case FieldOp::Lattice:
      // A strut lattice of constant thickness is a distance (see
      // lattice_field()); a graded one only approximates one.
      if (children_.empty()) return lipschitz(*this, box);
      return {};
    case FieldOp::Tpms:
    case FieldOp::Instances:
      return {};
  }
  return {};
}

Field constant_field(double value) { return make(FieldOp::Constant, {value}); }

Field sphere_field(const dvec3& c, double radius) {
  return make(FieldOp::Sphere, {c.x, c.y, c.z, radius});
}

Field box_field(const dvec3& c, const dvec3& size) {
  return make(FieldOp::Box, {c.x, c.y, c.z, size.x * 0.5, size.y * 0.5, size.z * 0.5});
}

Field cylinder_field(const dvec3& c, const dvec3& axis, double radius, double height) {
  namespace L = field_layout;
  const dvec3 a = normalize(axis);
  std::vector<double> n(L::kCylinderNumbers);
  put_vec(n, L::kCylinderCentre, c);
  put_vec(n, L::kCylinderAxis, a);
  n[L::kCylinderRadius] = radius;
  n[L::kCylinderHalfHeight] = height * 0.5;
  return make(FieldOp::Cylinder, std::move(n));
}

Field plane_field(const dvec3& p, const dvec3& normal) {
  const dvec3 nn = normalize(normal);
  return make(FieldOp::Plane, {p.x, p.y, p.z, nn.x, nn.y, nn.z});
}

Field half_space_field(const dvec3& p, const dvec3& normal) {
  const dvec3 nn = normalize(normal);
  return make(FieldOp::HalfSpace, {p.x, p.y, p.z, nn.x, nn.y, nn.z});
}

Field mesh_signed_field(std::shared_ptr<const TriangleDistance> mesh) {
  return make(FieldOp::MeshSigned, {}, {}, std::move(mesh));
}

Field mesh_unsigned_field(std::shared_ptr<const TriangleDistance> mesh) {
  return make(FieldOp::MeshUnsigned, {}, {}, std::move(mesh));
}

Field union_field(Field a, Field b) { return make(FieldOp::Union, {}, {std::move(a), std::move(b)}); }
Field intersection_field(Field a, Field b) {
  return make(FieldOp::Intersection, {}, {std::move(a), std::move(b)});
}
Field difference_field(Field a, Field b) {
  return make(FieldOp::Difference, {}, {std::move(a), std::move(b)});
}
Field smooth_union_field(Field a, Field b, double radius) {
  return make(FieldOp::SmoothUnion, {radius}, {std::move(a), std::move(b)});
}
Field smooth_intersection_field(Field a, Field b, double radius) {
  return make(FieldOp::SmoothIntersection, {radius}, {std::move(a), std::move(b)});
}
Field smooth_difference_field(Field a, Field b, double radius) {
  return make(FieldOp::SmoothDifference, {radius}, {std::move(a), std::move(b)});
}
Field offset_field(Field a, double distance) {
  return make(FieldOp::Offset, {distance}, {std::move(a)});
}
Field shell_field(Field a, double thickness) {
  return make(FieldOp::Shell, {thickness}, {std::move(a)});
}
Field negate_field(Field a) { return make(FieldOp::Negate, {}, {std::move(a)}); }
Field abs_field(Field a) { return make(FieldOp::Abs, {}, {std::move(a)}); }
Field add_field(Field a, Field b) { return make(FieldOp::Add, {}, {std::move(a), std::move(b)}); }
Field multiply_field(Field a, Field b) {
  return make(FieldOp::Multiply, {}, {std::move(a), std::move(b)});
}
Field scale_field(Field a, double factor) { return make(FieldOp::Scale, {factor}, {std::move(a)}); }
Field clamp_field(Field a, double lo, double hi) {
  return make(FieldOp::Clamp, {lo, hi}, {std::move(a)});
}

namespace {

std::vector<double> infill_numbers(int kind, double cell, const dvec3& o, double thickness) {
  namespace L = field_layout;
  std::vector<double> n(L::kInfillNumbers);
  n[L::kInfillKind] = static_cast<double>(kind);
  n[L::kInfillCell] = cell;
  put_vec(n, L::kInfillOrigin, o);
  n[L::kInfillThickness] = thickness;
  return n;
}

}  // namespace

Field lattice_field(LatticeCell kind, double cell, const dvec3& o, double thickness, Field grade) {
  std::vector<Field> children;
  if (grade) children.push_back(std::move(grade));
  return make(FieldOp::Lattice,
              infill_numbers(static_cast<int>(kind), cell, o, grade ? 0.0 : thickness),
              std::move(children));
}

Field tpms_field(TpmsSurface kind, double cell, const dvec3& o, double thickness, Field grade) {
  std::vector<Field> children;
  if (grade) children.push_back(std::move(grade));
  return make(FieldOp::Tpms,
              infill_numbers(static_cast<int>(kind), cell, o, grade ? 0.0 : thickness),
              std::move(children));
}

Field instances_field(Field templ, const FrameSet& frames, double radius) {
  namespace L = field_layout;
  static_assert(L::kInstancesRadius == 0 && L::kInstancesFirst == 1 && L::kInstanceOrigin == 9 &&
                    L::kInstanceReach == 12 && L::kInstanceStride == 13,
                "instances_field() appends in this order");
  std::vector<double> n{radius};
  n.reserve(L::kInstancesFirst + L::kInstanceStride * frames.frames.size());
  for (const auto& f : frames.frames) {
    const core::dtransform t = core::to_fp64(f);
    const auto inv = core::inverse(t);
    if (!inv) continue;  // a degenerate frame places nothing
    for (std::size_t r = 0; r < 3; ++r) {
      for (std::size_t c = 0; c < 3; ++c) n.push_back(inv->linear(r, c));
    }
    n.push_back(t.translation.x);
    n.push_back(t.translation.y);
    n.push_back(t.translation.z);
    double scale = 0.0;
    for (const auto& col : t.linear.cols) scale = std::max(scale, length(col));
    n.push_back(radius * scale);
  }
  return make(FieldOp::Instances, std::move(n), {std::move(templ)});
}

Field voronoi_field(const FrameSet& frames, double thickness) {
  namespace L = field_layout;
  static_assert(L::kVoronoiThickness == 0 && L::kVoronoiOrigin == 1 && L::kVoronoiCell == 4 &&
                    L::kVoronoiDims == 5 && L::kVoronoiStarts == 8,
                "voronoi_field() writes in this order");
  std::vector<dvec3> seeds;
  seeds.reserve(frames.frames.size());
  constexpr double kInf = std::numeric_limits<double>::infinity();
  dvec3 lo{kInf, kInf, kInf};
  dvec3 hi{-kInf, -kInf, -kInf};
  for (const auto& f : frames.frames) {
    const dvec3 s = core::to_fp64(f.translation);
    seeds.push_back(s);
    lo = dvec3{std::min(lo.x, s.x), std::min(lo.y, s.y), std::min(lo.z, s.z)};
    hi = dvec3{std::max(hi.x, s.x), std::max(hi.y, s.y), std::max(hi.z, s.z)};
  }
  const std::size_t count = seeds.size();
  if (count == 0) lo = hi = dvec3{};
  const double sides[3] = {hi.x - lo.x, hi.y - lo.y, hi.z - lo.z};
  const double longest = std::max(sides[0], std::max(sides[1], sides[2]));
  // The finest grid of cells `longest / m` wide, m up to kVoronoiMaxDim,
  // with no more cells than seeds; one cell when the seeds share a point.
  // Whole-number arithmetic and one division: the same on every platform.
  double cell = 1.0;
  std::int64_t dims[3] = {1, 1, 1};
  if (longest > 0.0) {
    for (auto m = static_cast<std::int64_t>(L::kVoronoiMaxDim); m >= 1; --m) {
      const double c = longest / static_cast<double>(m);
      std::int64_t d[3];
      double product = 1.0;
      for (std::size_t k = 0; k < 3; ++k) {
        d[k] = std::min<std::int64_t>(m, static_cast<std::int64_t>(std::floor(sides[k] / c)) + 1);
        product *= static_cast<double>(d[k]);
      }
      if (product <= static_cast<double>(count) || m == 1) {
        cell = c;
        for (std::size_t k = 0; k < 3; ++k) dims[k] = d[k];
        break;
      }
    }
  }
  const auto cells = static_cast<std::size_t>(dims[0] * dims[1] * dims[2]);
  const double origin[3] = {lo.x, lo.y, lo.z};
  std::vector<std::size_t> owner(count);
  for (std::size_t i = 0; i < count; ++i) {
    const double pk[3] = {seeds[i].x, seeds[i].y, seeds[i].z};
    std::int64_t c[3];
    for (std::size_t k = 0; k < 3; ++k) {
      const double f = std::floor((pk[k] - origin[k]) / cell);
      c[k] = static_cast<std::int64_t>(std::clamp(f, 0.0, static_cast<double>(dims[k] - 1)));
    }
    owner[i] = static_cast<std::size_t>((c[2] * dims[1] + c[1]) * dims[0] + c[0]);
  }
  std::vector<std::size_t> order(count);
  for (std::size_t i = 0; i < count; ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(),
                   [&](std::size_t x, std::size_t y) { return owner[x] < owner[y]; });

  std::vector<double> n;
  n.reserve(L::kVoronoiStarts + cells + 1 + 3 * count);
  n.push_back(thickness);
  n.push_back(lo.x);
  n.push_back(lo.y);
  n.push_back(lo.z);
  n.push_back(cell);
  for (std::size_t k = 0; k < 3; ++k) n.push_back(static_cast<double>(dims[k]));
  std::size_t next = 0;
  for (std::size_t c = 0; c < cells; ++c) {
    n.push_back(static_cast<double>(next));
    while (next < count && owner[order[next]] == c) ++next;
  }
  n.push_back(static_cast<double>(count));
  for (const std::size_t i : order) {
    n.push_back(seeds[i].x);
    n.push_back(seeds[i].y);
    n.push_back(seeds[i].z);
  }
  return make(FieldOp::Voronoi, std::move(n));
}

// --- sampling ------------------------------------------------------------------------

dvec3 GridSpec::point(std::uint32_t i, std::uint32_t j, std::uint32_t k) const {
  return {origin.x + static_cast<double>(i) * cell, origin.y + static_cast<double>(j) * cell,
          origin.z + static_cast<double>(k) * cell};
}

void hash_append(Hasher& h, const GridSpec& g) {
  h.add(g.origin).add(g.cell).add(g.nx).add(g.ny).add(g.nz);
}

core::Result<GridSpec> grid_covering(const dbox3& box, double cell) {
  if (box.is_empty()) {
    return Diagnostic::error("proc.sample.empty", "There's no box to sample: it's empty");
  }
  const dvec3 size = box.size();
  if (cell == 0.0) cell = std::max(size.x, std::max(size.y, size.z)) / 64.0;
  if (!(cell > 0.0) || !std::isfinite(cell)) {
    return Diagnostic::error("proc.sample.empty",
                             fmt::format("A grid cell of {} mm can't sample anything", cell));
  }
  const auto count = [&](double extent) {
    return std::ceil(extent / cell) + 1.0;
  };
  const double nx = count(size.x);
  const double ny = count(size.y);
  const double nz = count(size.z);
  if (nx * ny * nz > static_cast<double>(kMaxGridSamples)) {
    return Diagnostic::error(
        "proc.sample.too_large",
        fmt::format("A {} mm cell over this box needs {:.0f} samples, more than the {} allowed; "
                    "use a larger cell",
                    cell, nx * ny * nz, kMaxGridSamples));
  }
  GridSpec g;
  g.origin = box.min;
  g.cell = cell;
  g.nx = static_cast<std::uint32_t>(nx);
  g.ny = static_cast<std::uint32_t>(ny);
  g.nz = static_cast<std::uint32_t>(nz);
  return g;
}

Hash256 SampledField::hash() const {
  Hasher h;
  h.add(std::string_view("vstudio.proc.samples"));
  h.add(grid);
  h.add(static_cast<std::uint64_t>(values.size()));
  // The bytes add(float) writes, value by value, handed over in blocks (H5:
  // one BLAKE3 update per float was most of the time on large grids).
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

namespace {

std::mutex& backend_mutex() {
  static std::mutex m;
  return m;
}
std::shared_ptr<SamplingBackend>& backend_slot() {
  static std::shared_ptr<SamplingBackend> b;
  return b;
}

}  // namespace

void set_sampling_backend(std::shared_ptr<SamplingBackend> backend) {
  const std::lock_guard lock(backend_mutex());
  backend_slot() = std::move(backend);
}

std::shared_ptr<SamplingBackend> sampling_backend() {
  const std::lock_guard lock(backend_mutex());
  return backend_slot();
}

SampledField sample(const FieldExpr& field, const GridSpec& grid, eval::ThreadPool* pool,
                    const eval::CancellationToken* cancel, bool* cancelled) {
  if (const auto backend = sampling_backend()) {
    SampledField out;
    out.grid = grid;
    bool stopped = false;
    if (backend->sample(field, grid, out.values, cancel, &stopped) && out.values.size() == grid.size()) {
      if (cancelled != nullptr) *cancelled = stopped;
      return out;
    }
  }
  return sample_cpu(field, grid, pool, cancel, cancelled);
}

SampledField sample_cpu(const FieldExpr& field, const GridSpec& grid, eval::ThreadPool* pool,
                        const eval::CancellationToken* cancel, bool* cancelled) {
  SampledField out;
  out.grid = grid;
  out.values.assign(grid.size(), 0.0f);
  std::atomic<bool> stopped{false};
  const auto slice = [&](std::size_t k) {
    if (cancel != nullptr && cancel->cancelled()) {
      stopped = true;
      return;
    }
    const auto kk = static_cast<std::uint32_t>(k);
    for (std::uint32_t j = 0; j < grid.ny; ++j) {
      for (std::uint32_t i = 0; i < grid.nx; ++i) {
        out.values[grid.index(i, j, kk)] = static_cast<float>(field.eval(grid.point(i, j, kk)));
      }
    }
  };
  if (pool != nullptr) {
    pool->run(grid.nz, slice);
  } else {
    for (std::size_t k = 0; k < grid.nz; ++k) slice(k);
  }
  if (cancelled != nullptr) *cancelled = stopped.load();
  return out;
}

}  // namespace vs::proc
