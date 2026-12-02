#pragma once

#include "persist/ProjectPersist.h"

#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <string>

struct App;

namespace document_detail {
class DocumentMutation;
// One entry per processor node. An absent value marks a working processor;
// a string marks an unavailable processor and may supply its creation error.
using ProcessorAvailability = std::map<std::string, std::optional<std::string>>;

// Detached state for Undo/Redo. Availability stays in memory.
struct GradeSnapshot {
  PersistGrade grade;
  ProcessorAvailability processorAvailability;
};
}

// Current-photo history, owned by App and used only on its control thread.
// No processor instances, image buffers, scheduling or persistence policy.
class GradeHistory {
 public:
  static constexpr size_t defaultUndoSteps = 100;
  static constexpr size_t defaultMemoryLimit = 64 * 1024 * 1024;
  explicit GradeHistory(size_t undoSteps = defaultUndoSteps, size_t memoryLimit = defaultMemoryLimit)
      : undoSteps_(undoSteps), memoryLimit_(memoryLimit) {}

  void clear() noexcept;
  // An optional scope reuses the completed edit's existing execution exclusion.
  bool reset(App &app, const document_detail::DocumentMutation *mutation = nullptr);
  bool recordCompletedEdit(App &app, const document_detail::DocumentMutation *mutation = nullptr);
  bool recordMetadataChange(App &app);  // Colours/layout only; never synchronises processors.
  void noteUnrecordedEdit() noexcept { if (!entries_.empty()) pending_ = Pending::Grade; }
  void notePositionChange() noexcept { if (!entries_.empty() && pending_ == Pending::None) pending_ = Pending::Metadata; }
  // UI returned a clean layout gesture to its start; processor failures remain pending.
  void cancelPositionChange() noexcept { if (pending_ == Pending::Metadata) pending_ = Pending::None; }
  bool undo(App &app);
  bool redo(App &app);

  bool canUndo() const { return pending_ == Pending::None && !entries_.empty() && cursor_ > 0; }
  bool canRedo() const { return pending_ == Pending::None && cursor_ + 1 < entries_.size(); }
  bool hasUnrecordedEdit() const { return pending_ != Pending::None; }
  bool needsFullCapture() const { return pending_ == Pending::Grade; }
  size_t size() const { return entries_.size(); }
  size_t cursor() const { return cursor_; }
  size_t bytes() const { return bytes_; }
  // Retained allocations plus a conventional tree-node overhead estimate;
  // excludes temporary capture/codec/reconstruction work and allocator metadata.
  static size_t snapshotBytes(const document_detail::GradeSnapshot &snapshot);

 private:
  struct Entry { document_detail::GradeSnapshot snapshot; size_t bytes = 0; };
  void recordSnapshot(document_detail::GradeSnapshot snapshot);
  bool replay(App &app, bool forward);
  std::deque<Entry> entries_;
  size_t cursor_ = 0, bytes_ = 0;
  size_t undoSteps_, memoryLimit_;
  enum class Pending { None, Metadata, Grade };
  Pending pending_ = Pending::None;
};
