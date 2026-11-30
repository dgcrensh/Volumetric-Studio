#include "vs/proc/generator.hpp"

#include <algorithm>
#include <optional>
#include <utility>

#include <fmt/format.h>

#include "vs/eval/measure.hpp"
#include "vs/mesh/seam_library.hpp"
#include "vs/proc/check.hpp"

namespace vs::proc {

using core::Diagnostic;
using core::Diagnostics;
using model::VolumeStatus;

std::size_t FieldContents::memory_bytes() const {
  return sizeof(FieldContents) + value_bytes(Value(field)) +
         samples.memory_bytes() + stitched.capacity() * sizeof(core::Id);
}

Hash256 FieldContents::hash() const {
  Hasher h;
  h.add(std::string_view("vstudio.proc.field_contents"));
  h.add(field != nullptr);
  if (field) h.add(field->hash());
  h.add(samples.hash());
  h.add(static_cast<std::uint64_t>(stitched.size()));
  for (const auto& id : stitched) h.add(id);
  return h.finalize();
}

ProceduralGenerator::ProceduralGenerator(const NodeRegistry& registry) : registry_(registry) {}

namespace {

// Contents that failed before running anything.
eval::ContentsGenerator::Job failed(Diagnostics diagnostics) {
  return [d = std::move(diagnostics)](eval::GeneratedContents& out) {
    out.status = VolumeStatus::Failed;
    out.diagnostics = d;
  };
}

std::vector<model::OutputResult> unmeasured(const model::Volume& v) {
  std::vector<model::OutputResult> out;
  for (const auto& o : v.outputs) out.push_back({o.id, std::nullopt});
  return out;
}

}  // namespace

std::vector<model::OutputResult> measure(const model::Volume& volume, const core::SubjectRef& subject,
                                         const mesh::Mesh& mesh,
                                         const std::map<std::string, double, std::less<>>& published,
                                         eval::ThreadPool& pool, Diagnostics& diagnostics) {
  std::vector<model::OutputResult> out = eval::measure_mesh(volume, mesh, pool);
  for (std::size_t i = 0; i < volume.outputs.size(); ++i) {
    const model::PublishedOutput& o = volume.outputs[i];
    if (o.quantity != model::OutputQuantity::Published) continue;
    const auto it = published.find(o.name);
    if (it != published.end()) {
      out[i].value = it->second;
      continue;
    }
    diagnostics.add(Diagnostic::warning(
        "proc.output.unpublished",
        fmt::format("'{}': its graph publishes no '{}' (add an output.publish node named so)",
                    subject.label, o.name),
        {subject}));
  }
  return out;
}

eval::ContentsGenerator::Job ProceduralGenerator::prepare(
    const model::Document& document, const model::DocumentBuild& layout, std::size_t index,
    const core::ProductSettings& settings, eval::ThreadPool& pool,
    const eval::CancellationToken& cancel) {
  const model::Volume& v = document.volumes.at(index);
  const core::SubjectRef self = document.volume_subject(v.id);
  const auto* contents = std::get_if<model::ProceduralContents>(&v.contents);
  if (contents == nullptr) {
    Diagnostics d;
    d.add(Diagnostic::error("proc.json.parse",
                            fmt::format("'{}' isn't a procedural volume", self.label), {self}));
    return failed(std::move(d));
  }

  auto parsed = graph_from_json(contents->graph);
  if (!parsed) {
    Diagnostic d = parsed.error();
    d.message = fmt::format("'{}': {}", self.label, d.message);
    d.subjects.push_back(self);
    Diagnostics ds;
    ds.add(std::move(d));
    return failed(std::move(ds));
  }
  auto graph = std::make_shared<const Graph>(std::move(parsed).value());

  {
    Diagnostics checked = check_volume_graph(*graph, document, v.id, registry_);
    if (checked.has_errors()) {
      Diagnostics ds;
      for (auto d : checked) {
        d.subjects.push_back(self);
        ds.add(std::move(d));
      }
      return failed(std::move(ds));
    }
  }

  auto gathered = gather_inputs(document, layout, index, settings,
                                {boundary_faces_read(*graph, registry_)});
  if (!gathered) {
    Diagnostics ds;
    ds.add(gathered.error());
    return failed(std::move(ds));
  }
  auto inputs = std::make_shared<const GraphInputs>(std::move(gathered).value());
  auto outputs = unmeasured(v);
  // The seams it must conform to; the library made the same ones, failures
  // included, so those are reported there, not here.
  auto seams = std::make_shared<const std::vector<mesh::Seam>>(
      mesh::build_seams(document, layout, settings, v.id).seams);

  auto volume = std::make_shared<const model::Volume>(v);
  return [this, graph, inputs, outputs, seams, volume, &pool, cancel](eval::GeneratedContents& out) {
    // M16: a cancelled evaluation stops the job between its stages (the
    // graph's nodes, the sampling's slices, before and after meshing).
    EvaluateGraphOptions options;
    options.cache = &cache_;
    options.pool = &pool;
    options.cancel = &cancel;
    GraphEvaluation ev = evaluate_graph(*graph, *inputs, options, registry_);
    evaluated_ += ev.evaluated;
    hits_ += ev.cache_hits;
    if (ev.cancelled || cancel.cancelled()) {
      out.cancelled = true;
      return;
    }
    out.outputs = outputs;
    out.diagnostics = ev.diagnostics;
    if (!ev.ok()) {
      out.status = VolumeStatus::Failed;
      return;
    }
    // The lattice over the boundary's box, sampled only in tiles the
    // clipped surface may cross (decision 0043).
    const auto fail_sampling = [&](Diagnostic d) {
      for (const auto& n : graph->nodes) {
        if (n.type == "output") d.subjects.push_back(node_subject(n));
      }
      d.subjects.push_back(inputs->volume_subject);
      out.diagnostics.add(std::move(d));
      out.status = VolumeStatus::Failed;
    };
    auto grid = lattice_covering(inputs->bounds, ev.cell_size);
    if (!grid) return fail_sampling(grid.error());
    TileOptions tiling;
    tiling.boundary = inputs->boundary.get();
    tiling.inset = kContentsInset;
    auto tiles = classify_tiles(**ev.contents, *grid, tiling, &pool, &cancel);
    if (cancel.cancelled()) {
      out.cancelled = true;
      return;
    }
    if (!tiles) return fail_sampling(tiles.error());
    auto fc = std::make_shared<FieldContents>();
    fc->field = *ev.contents;
    bool sampling_cancelled = false;
    const std::shared_ptr<const TileLayout> kept = std::move(tiles).value();
    // When nearly every tile is stored and a backend (the GPU) is
    // installed, the whole grid goes through the backends as before
    // decision 0043: they take dense grids only. The mesh and the kept
    // samples are the same either way.
    const bool backends = sampling_backend() != nullptr || meshing_backend() != nullptr;
    const bool dense = backends && grid->size() <= kMaxGridSamples && 4 * kept->evaluated >= 3 * grid->size();
    std::optional<SampledField> whole;
    if (dense) {
      whole = sample(*fc->field, *grid, &pool, &cancel, &sampling_cancelled);
      if (!sampling_cancelled && !cancel.cancelled()) fc->samples = from_dense(*whole, kept);
    } else {
      fc->samples = sample_tiles(*fc->field, kept, &pool, &cancel, &sampling_cancelled);
    }
    if (sampling_cancelled || cancel.cancelled()) {
      out.cancelled = true;
      return;
    }
    ContentsMesh cm =
        whole ? mesh_contents(*whole, *inputs->boundary, *seams, inputs->volume_subject, &pool, &cancel)
              : mesh_contents(fc->samples, *inputs->boundary, *seams, inputs->volume_subject, &pool, &cancel);
    whole.reset();
    if (cm.cancelled || cancel.cancelled()) {
      out.cancelled = true;
      return;
    }
    out.diagnostics.append(cm.diagnostics);
    fc->stitched = std::move(cm.stitched);
    fc->moved_vertices = cm.moved_vertices;
    out.extra = std::move(fc);
    if (!cm.ok()) {
      out.status = VolumeStatus::Failed;
      return;
    }
    out.outputs = measure(*volume, inputs->volume_subject, cm.mesh, ev.published, pool, out.diagnostics);
    out.mesh = std::move(cm.mesh);
    out.status = VolumeStatus::Current;
  };
}

eval::LayoutOutcome ProceduralGenerator::generate(const model::Document& document,
                                                  const model::DocumentBuild& layout,
                                                  std::size_t index,
                                                  const core::ProductSettings& settings,
                                                  eval::ThreadPool& pool,
                                                  const eval::CancellationToken& cancel) {
  eval::LayoutOutcome out;
  const model::Volume& v = document.volumes.at(index);
  const core::SubjectRef self = document.volume_subject(v.id);
  // As prepare() does: the node first where there is one, the volume last.
  const auto with_self = [&](Diagnostic d) {
    const bool named = std::any_of(d.subjects.begin(), d.subjects.end(),
                                   [&](const core::SubjectRef& s) { return s.id == v.id; });
    if (!named) d.subjects.push_back(self);
    return d;
  };
  const auto* contents = std::get_if<model::CompositeContents>(&v.contents);
  if (contents == nullptr || !contents->generates()) {
    out.diagnostics.add(Diagnostic::error(
        "proc.json.parse", fmt::format("'{}' isn't a composite with a generator", self.label),
        {self}));
    return out;
  }
  auto parsed = graph_from_json(contents->generator);
  if (!parsed) {
    Diagnostic d = parsed.error();
    d.message = fmt::format("'{}': {}", self.label, d.message);
    out.diagnostics.add(with_self(std::move(d)));
    return out;
  }
  const Graph& graph = parsed.value();
  if (Diagnostics checked = check_volume_graph(graph, document, v.id, registry_);
      checked.has_errors()) {
    for (auto d : checked) out.diagnostics.add(with_self(std::move(d)));
    return out;
  }
  auto inputs = gather_inputs(document, layout, index, settings,
                              {boundary_faces_read(graph, registry_)});
  if (!inputs) {
    out.diagnostics.add(with_self(inputs.error()));
    return out;
  }
  EvaluateGraphOptions options;
  options.cache = &cache_;
  options.pool = &pool;
  options.cancel = &cancel;
  GraphEvaluation ev = evaluate_graph(graph, *inputs, options, registry_);
  evaluated_ += ev.evaluated;
  hits_ += ev.cache_hits;
  for (auto d : ev.diagnostics) out.diagnostics.add(with_self(std::move(d)));
  if (!ev.ok() || !ev.children || !*ev.children) return out;
  out.layout = **ev.children;
  return out;
}

std::shared_ptr<ProceduralGenerator> install(eval::Engine& engine) {
  auto g = std::make_shared<ProceduralGenerator>();
  engine.set_generator(model::VolumeKind::Procedural, g);
  engine.set_layout_generator(g);
  return g;
}

const FieldContents* field_contents(const eval::VolumeResult& result) {
  if (!result.contents) return nullptr;
  return dynamic_cast<const FieldContents*>(result.contents->extra.get());
}

const mesh::Mesh* contents_mesh(const eval::VolumeResult& result) {
  if (!result.contents || !result.contents->mesh) return nullptr;
  return &*result.contents->mesh;
}

}  // namespace vs::proc
