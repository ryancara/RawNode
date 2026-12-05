#include "RenderRuntime.h"

#include "AppState.h"
#include "RenderPipeline.h"

#include <algorithm>
#include <cassert>
#include <utility>
#include <exception>

namespace {
constexpr char kRenderingStatus[] = "Rendering...";
}

RenderRuntime::RenderRuntime(App &app) noexcept : app_(app)
#ifndef NDEBUG
    , controlThread_(std::this_thread::get_id())
#endif
{}

RenderRuntime::~RenderRuntime() noexcept { shutdown(); }

void RenderRuntime::start() {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || previewThread_.joinable()) return;
  previewThread_ = std::thread([this] { runPreview(); });
}

void RenderRuntime::shutdown() noexcept {
  assertControlThread();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    assert(!exportBusy_ && !exportThread_.joinable());
    if (!stopping_) {
      stopping_ = true;
      ++epoch_;
      previewPending_ = quietPending_ = displayPending_ = false;
      observe(Event::Stopping);
    }
  }
  workCv_.notify_one();
  join(previewThread_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    assert(!previewBusy_ && !exportBusy_);
    observe(Event::Stopped);
  }
}

void RenderRuntime::requestPreview() {
  assertControlThread();
  requestPreview(false);
}

void RenderRuntime::requestDisplayRefresh() {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  // Display demand neither advances cancellation nor creates processor work.
  displayPending_ = true;
  workCv_.notify_one();
}

bool RenderRuntime::canCaptureSnapshot() const {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  return !stopping_ && !exportBusy_ && mutationDepth_ == 0 && !app_.isPhotoProtected();
}

bool RenderRuntime::exportInProgress() const {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  return exportBusy_;
}

bool RenderRuntime::canEditParameters() const {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  return !exportBusy_ && !app_.isPhotoProtected();
}

uint64_t RenderRuntime::previewDemand() const {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  return previewDemand_;
}

RenderRuntime::Export RenderRuntime::acquireExport() {
  assertControlThread();
  std::unique_lock<std::mutex> lock(mutex_);
  if (stopping_ || exportBusy_ || mutationDepth_ != 0) return Export(nullptr);
  try {
    pendingEndpoint_ = inspection_ ? inspection_ : std::make_shared<OutputRef>(app_.documentOutput);
  } catch (...) {
    // Acquisition has not closed dispatch or taken ownership yet.
    try { app_.setStatus("Export failed: Could not allocate preview request"); } catch (...) {}
    return Export(nullptr);
  }
  // Keep dispatch closed across cancellation and acquisition, just as for a
  // document edit. No restored preview can overtake the export barrier.
  ++mutationDepth_;
  // Export recovery stays quiet even when it interrupts ordinary demand.
  // Retire any progress message still owned by that demand.
  const auto interruptedStatus = statusPending_ ? statusPending_ : statusBusy_;
  if (interruptedStatus) app_.clearStatus(kRenderingStatus, *interruptedStatus);
  statusPending_.reset();
  if (previewBusy_) observe(Event::ExportWaiting);
  cancelAndDrainPreview(lock);
  exportBusy_ = true;
  --mutationDepth_;
  observe(Event::ExportAcquired);
  return Export(this);
}

RenderRuntime::Export::~Export() noexcept {
  if (runtime_) runtime_->finishExport();
}

void RenderRuntime::Export::startOwned(std::function<void()> work) {
  assert(runtime_);
  runtime_->assertControlThread();
  std::lock_guard<std::mutex> lock(runtime_->mutex_);
  assert(!runtime_->exportThread_.joinable());
  runtime_->exportThread_ = std::thread(std::move(work));
}

void RenderRuntime::joinExport() {
  assertControlThread();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (exportThread_.joinable()) observe(Event::ExportJoining);
  }
  join(exportThread_);
}

void RenderRuntime::finishExport() noexcept {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  assert(exportBusy_ && !exportThread_.joinable());
  exportBusy_ = false;
  queuePreview(true);                   // Does nothing once shutdown has begun.
  observe(Event::ExportReleased);       // Final export status must already exist.
  idleCv_.notify_all();
  workCv_.notify_one();
}

bool RenderRuntime::beginMutation() {
  assertControlThread();
  std::unique_lock<std::mutex> lock(mutex_);
  assert(!exportBusy_);                  // The control thread owns both gates.
  ++mutationDepth_;                     // Close the gate before draining.
  if (previewBusy_) observe(Event::MutationWaiting);
  // Carry reporting intent; completeMutation alone schedules recovery.
  if (!statusPending_) statusPending_ = statusBusy_;
  return cancelAndDrainPreview(lock);
}

void RenderRuntime::completeMutation(bool changed, bool interrupted) noexcept {
  assertControlThread();
  try {
    if (changed) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (inspection_ && !findOutput(GraphView{app_.nodes, app_.primarySource, app_.documentOutput}, *inspection_)) {
        inspection_.reset();
        overlayInspection_ = false;
        display_detail::clearPresentation(app_);
      }
    }
    if (changed || interrupted) requestPreview(!changed);
  } catch (...) {
    // Source conversion may allocate. Recovery failure must not strand the
    // mutation gate or replace the meaningful operation status.
  }
  std::lock_guard<std::mutex> lock(mutex_);
  // Any final preview request was made above while mutationDepth_ still closes
  // dispatch, so later demand cannot run ahead of the completed edit.
  // Observers see that same boundary.
  observe(Event::MutationCompleted);
  assert(mutationDepth_ > 0);
  --mutationDepth_;
  if (mutationDepth_ == 0 && (previewPending_ || displayPending_)) workCv_.notify_one();
}

void RenderRuntime::requestPreview(bool quiet) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  pendingEndpoint_ = inspection_ ? inspection_ : std::make_shared<OutputRef>(app_.documentOutput);
  ++previewDemand_;
  ++epoch_;
  queuePreview(quiet);
  if (mutationDepth_ == 0) workCv_.notify_one();
}

void RenderRuntime::requestInspection(const OutputRef &endpoint, bool overlay) {
  assertControlThread();
  auto request = std::make_shared<OutputRef>(endpoint);
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  if (!pendingEndpoint_ || *pendingEndpoint_ != endpoint || overlay != overlayInspection_)
    display_detail::clearPresentation(app_);
  inspection_ = pendingEndpoint_ = std::move(request);
  overlayInspection_ = overlay;
  ++previewDemand_;
  ++epoch_;
  queuePreview(false);
  if (mutationDepth_ == 0) workCv_.notify_one();
}

void RenderRuntime::requestDocumentPreview() {
  assertControlThread();
  auto request = std::make_shared<OutputRef>(app_.documentOutput);
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  if (inspection_) display_detail::clearPresentation(app_);
  inspection_.reset();
  overlayInspection_ = false;
  pendingEndpoint_ = std::move(request);
  ++previewDemand_;
  ++epoch_;
  queuePreview(false);
  if (mutationDepth_ == 0) workCv_.notify_one();
}

void RenderRuntime::resetInspection() {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  if (inspection_) display_detail::clearPresentation(app_);
  inspection_.reset();
  overlayInspection_ = false;
}

std::optional<OutputRef> RenderRuntime::inspectionEndpoint() const {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  if (inspection_) return *inspection_;
  return std::nullopt;
}

bool RenderRuntime::overlayInspection() const {
  assertControlThread();
  std::lock_guard<std::mutex> lock(mutex_);
  return overlayInspection_;
}

EvaluationResult RenderRuntime::evaluateOwned(const OutputRef &endpoint, const EvaluationContext &context,
                                             ImageValue source, const RenderCancellation &cancellation) {
  if (beforeEvaluation_) beforeEvaluation_(evaluationContext_);
  return evaluateGraph({app_.nodes, app_.primarySource, app_.documentOutput}, endpoint, context,
                        std::move(source), cancellation, testExecutor_);
}

EvaluationResult RenderRuntime::evaluateOwned(GraphView graph, const EvaluationContext &context,
                                             ImageValue source) {
  if (beforeEvaluation_) beforeEvaluation_(evaluationContext_);
  return evaluateGraph(graph, graph.documentOutput, context, std::move(source), {}, testExecutor_);
}

void RenderRuntime::queuePreview(bool quiet) {
  if (stopping_) return;
  if (!quiet) statusPending_ = app_.getStatusRevision();
  // Both request kinds share one domain; recovery cannot downgrade a normal
  // request already queued by a later edit (including a nested edit).
  quietPending_ = quiet && (!previewPending_ || quietPending_);
  previewPending_ = true;
}

bool RenderRuntime::cancelAndDrainPreview(std::unique_lock<std::mutex> &lock) {
  const bool interrupted = previewPending_ || previewBusy_ || displayPending_;
  ++epoch_;
  previewPending_ = quietPending_ = displayPending_ = false;
  idleCv_.wait(lock, [&] { return !previewBusy_; });
  return interrupted;
}

void RenderRuntime::runPreview() {
  struct BusyGuard {
    RenderRuntime &runtime;
    ~BusyGuard() { runtime.finishPreview(); }
  };
  for (;;) {
    bool recolorOnly, quiet, overlay;
    std::optional<uint64_t> statusRevision;
    int gen;
    uint64_t demand;
    std::shared_ptr<const OutputRef> endpoint;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      workCv_.wait(lock, [&] {
        const bool ready = stopping_ ||
            ((previewPending_ || displayPending_) && !exportBusy_ && mutationDepth_ == 0);
        if (!ready) observe(Event::WorkerIdle);
        return ready;
      });
      if (stopping_) break;
      recolorOnly = !previewPending_ && displayPending_;
      quiet = !recolorOnly && quietPending_;
      statusRevision = statusPending_;
      statusBusy_ = statusRevision;
      statusPending_.reset();
      previewPending_ = quietPending_ = displayPending_ = false;
      previewBusy_ = true;
      gen = recolorOnly ? epoch_.load() : ++epoch_;
      demand = previewDemand_;
      endpoint = pendingEndpoint_;
      overlay = overlayInspection_;
    }
    BusyGuard busy{*this};
    // Includes evaluator bookkeeping, display allocations and unexpected
    // implementation exceptions, not just Processor::render exceptions.
    try {
      if (recolorOnly) {
        const auto snapshot = [&] {
          std::lock_guard<std::mutex> displayLock(app_.displayMutex);
          demand = app_.processed.demand; // Retain it even if copying the publication throws.
          return app_.processed; // Immutable shared value and publication identity.
        }();
        endpoint = snapshot.request;
        auto presentation = display_detail::preparePresentation(app_, snapshot.result, snapshot.overlayMask);
        if (beforePublication_) beforePublication_(publicationContext_, snapshot.result.requested);
        std::lock_guard<std::mutex> lock(mutex_);
        // Before the first preview request, a retained presentation may still
        // be refreshed. Once demand exists, its identity must match.
        if (gen == epoch_.load() && (!pendingEndpoint_ || snapshot.request == pendingEndpoint_) && !stopping_)
          display_detail::commitDisplayRefresh(app_, snapshot, std::move(presentation));
        continue;
      }
      const ImageValue source = app_.preview;
      // Startup and processor edits are valid before a photo is opened. Keep
      // the initial guidance; the evaluator still validates every actual Source.
      if (!endpoint || !source || source->px.empty() || source->w <= 0 || source->h <= 0 ||
          app_.full.px.empty() || app_.full.w <= 0 || app_.full.h <= 0) continue;
      if (!quiet || statusRevision) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (gen != epoch_.load() || stopping_) continue;
        // Recovery can resume progress only while the interrupted request's
        // revision is current. Keep the revision of the progress we posted.
        statusRevision = app_.setStatus(kRenderingStatus, quiet ? statusRevision : std::nullopt);
        statusBusy_ = statusRevision;
      }
      const RenderCancellation cancellation(epoch_, gen);
      // previewBusy_ owns this document until finishPreview; every Source
      // replacement drains that ownership through DocumentMutation.
      const EvaluationContext context{EvaluationPurpose::Preview, app_.full.w, app_.full.h,
                                       source->w, source->h};
      EvaluationResult result{*endpoint};
      std::optional<EvaluationResult> overlayMask;
      if (overlay) {
        if (beforeEvaluation_) beforeEvaluation_(evaluationContext_);
        auto pair = evaluateGraphPair({app_.nodes, app_.primarySource, app_.documentOutput},
                                     app_.documentOutput, *endpoint, context, source, cancellation, testExecutor_);
        result = std::move(pair.first);
        overlayMask = std::move(pair.second);
        if (result.state == EvaluationState::Available && overlayMask->state == EvaluationState::Available) {
          const auto placement = resolveMaskPlacement(result, overlayMask->requested);
          const char *message = nullptr;
          switch (placement.state) {
            case MaskPlacementState::Identity: case MaskPlacementState::Affine: break;
            case MaskPlacementState::Unknown:
              message = "Mask Overlay hidden: the image position cannot be established"; break;
            case MaskPlacementState::Ambiguous:
              message = "Mask Overlay hidden: this Mask appears in different image positions"; break;
            case MaskPlacementState::Absent:
              message = "Mask Overlay hidden: this Mask is not applied in this Preview"; break;
          }
          if (message) overlayMask->diagnostics.push_back({DiagnosticLevel::Warning, *endpoint, message});
        }
      } else result = evaluateOwned(*endpoint, context, source, cancellation);
      if (result.state == EvaluationState::Cancelled ||
          (overlayMask && overlayMask->state == EvaluationState::Cancelled) || cancellation.cancelled()) {
        std::lock_guard<std::mutex> lock(mutex_);
        // Supersession leaves progress to the successor or the owning operation.
        if (gen == epoch_.load() && statusRevision) app_.clearStatus(kRenderingStatus, *statusRevision);
        continue;
      }
      std::string status;
      if (result.state == EvaluationState::Available) {
        int w = 0, h = 0;
        if (const auto *image = std::get_if<ImageValue>(&result.value)) { w = (*image)->w; h = (*image)->h; }
        if (const auto *mask = std::get_if<MaskValue>(&result.value)) { w = (*mask)->w; h = (*mask)->h; }
        status = std::to_string(w) + "×" + std::to_string(h) + " preview";
      } else if (result.state == EvaluationState::Inactive) status = "Mask inactive (bypassed)";
      else status = result.state == EvaluationState::Unavailable ? "Preview unavailable" : "Render failed";
      for (const auto &diagnostic : result.diagnostics) status += " — " + diagnostic.message;
      if (overlayMask) {
        if (overlayMask->state == EvaluationState::Inactive) status += " — Mask inactive (bypassed)";
        else if (overlayMask->state != EvaluationState::Available) status += " — Mask Overlay unavailable";
        for (const auto &diagnostic : overlayMask->diagnostics) {
          const bool alreadyReported = std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
              [&](const EvaluationDiagnostic &existing) {
                return existing.endpoint == diagnostic.endpoint && existing.message == diagnostic.message;
              });
          if (!alreadyReported) status += " — " + diagnostic.message;
        }
      }
      auto presentation = display_detail::preparePresentation(app_, result, overlayMask);
      if (beforePublication_) beforePublication_(publicationContext_, *endpoint);
      // This same gate records endpoint demand/generation and protects typed
      // publication. An older Image or Mask cannot publish after a new request.
      std::lock_guard<std::mutex> lock(mutex_);
      if (gen != epoch_.load() || endpoint != pendingEndpoint_ || stopping_) continue;
      const bool reportStatus = !quiet || (result.state != EvaluationState::Available &&
                                           result.state != EvaluationState::Inactive) ||
          (overlayMask && overlayMask->state != EvaluationState::Available &&
                          overlayMask->state != EvaluationState::Inactive);
      display_detail::publishPreview(app_, std::move(result), gen, demand, endpoint,
                                     std::move(presentation), std::move(overlayMask));
      if (reportStatus || statusRevision)
        app_.setStatus(status, reportStatus ? std::nullopt : statusRevision);
    } catch (...) {
      reportPreviewException(endpoint, gen, demand);
    }
  }
}

void RenderRuntime::reportPreviewException(const std::shared_ptr<const OutputRef> &endpoint, int gen,
                                           uint64_t demand) noexcept {
  const auto error = std::current_exception();
  try {
    if (!endpoint) return;
    std::string message = "Unexpected preview exception";
    try { std::rethrow_exception(error); }
    catch (const std::exception &e) { message = e.what(); }
    catch (...) {}
    EvaluationResult result{*endpoint, std::nullopt, EvaluationState::Error, {}, {}};
    const auto *port = findOutput(GraphView{app_.nodes, app_.primarySource, app_.documentOutput}, *endpoint);
    if (port) result.valueType = port->type;
    result.diagnostics.push_back({DiagnosticLevel::Error, *endpoint, message});
    std::lock_guard<std::mutex> lock(mutex_);
    if (gen != epoch_.load() || stopping_) return;
    display_detail::publishPreview(app_, std::move(result), gen, demand, endpoint, {});
    app_.setStatus("Render failed: " + message);
  } catch (...) {
    // Even sustained allocation failure must not escape the worker or retain
    // a successful raster as though this request succeeded. The shared request
    // identity can still be retained without allocating strings/diagnostics.
    try {
      std::lock_guard<std::mutex> lock(mutex_);
      if (gen != epoch_.load() || stopping_) return;
      {
        std::lock_guard<std::mutex> displayLock(app_.displayMutex);
        app_.processed.generation = gen;
        app_.processed.demand = demand;
        app_.processed.request = endpoint;
        app_.processed.result.state = EvaluationState::Error;
        app_.processed.result.value = std::monostate{};
        app_.processed.result.valueType.reset();
        app_.processed.result.requested.nodeId.value.clear();
        app_.processed.result.requested.outputPortId.value.clear();
        app_.processed.result.diagnostics.clear();
        app_.processed.result.maskPlacements.clear();
        app_.processed.overlayMask.reset();
        app_.display = {};
        app_.displayRGBA.clear();
        app_.displayDirty = true;
      }
      try { app_.setStatus("Render failed"); } catch (...) {}
    } catch (...) {}
  }
}

void RenderRuntime::finishPreview() noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  previewBusy_ = false;
  statusBusy_.reset();
  idleCv_.notify_all();
}

void RenderRuntime::join(std::thread &worker) {
  // Move under the state lock so even self-test snapshots never race a thread
  // handle being assigned/joined. Joining itself cannot hold a worker's mutex.
  std::thread owned;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    owned = std::move(worker);
  }
  if (owned.joinable()) owned.join();
}

void RenderRuntime::observe(Event event) const noexcept {
  if (observer_) observer_(observerContext_, event);
}

void RenderRuntime::assertControlThread() const {
#ifndef NDEBUG
  assert(controlThread_ == std::this_thread::get_id() && "renderer operation requires the control thread");
#endif
}
