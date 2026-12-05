#pragma once

#include "imgio/ImageIO.h"
#include "GraphEvaluator.h"
#include "GradeHistory.h"
#include "Export.h"
#include "RenderRuntime.h"
#include "persist/ProjectPersist.h"
#include "persist/Preferences.h"
#include "platform/DirectoryDiscovery.h"
#include "ui/GraphCanvas.h"
#include "ui/ParamWidgets.h"
#include "ui/PresetPanel.h"
#include "ui/PreviewInteraction.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <variant>

struct ThumbReady {
  std::string path;
  std::vector<unsigned char> rgba;
  int w = 0, h = 0;
  int edge = 0;  // long-edge cap the job was rendered at
  enum class Kind { Ok, Fail } kind = Kind::Fail;
};

struct FilmstripEntry {
  std::string path;
  // Control-thread snapshot, loaded on folder refresh or successful marking.
  // Unknown/error is distinct from Unmarked and excluded from mark filters.
  std::optional<PhotoMark> mark;
  std::string markError;
  unsigned int tex = 0;
  int tw = 0, th = 0;
  bool thumbPending = true;
  bool thumbLoading = false;
  bool thumbFailed = false;
  int thumbLru = 0;
};

// Long-edge caps for 16:9 frames; 0 = no downscale.
inline constexpr struct {
  const char *label;
  int maxEdge;
} kPreviewRes[] = {
    {"720p", 1280},
    {"1080p", 1920},
    {"1440p", 2560},
    {"Full res", 0},
};
inline constexpr int kPreviewResCount = 4;

// Shared application state. UI.cpp owns the application loop and thumbnail
// teardown; RenderRuntime owns preview/export execution. Structural graph
// edits and preview-source rebuilds use DocumentMutation; parameter edits
// are excluded only during export. The dedicated mutexes below guard
// shared snapshots.
enum class InspectorEndpoint { Output };
using InspectorSelection = std::variant<std::monostate, NodeId, InspectorEndpoint>;

struct App {
  App() {
    Node source(NodeOperation::Source);
    source.id = primarySource;
    nodes.push_back(std::move(source));
  }
  // Preview/export workers borrow document/display/status fields. Stop them in
  // the destructor body while all members are alive, regardless of member order.
  ~App() noexcept {
    exportDialog.session.reset(); // Drain before tearing down the runtime or the live graph.
    renderer.shutdown();
  }

  GLFWwindow *window = nullptr;
  unsigned int tex = 0;
  int texW = 0, texH = 0;

  Image full;
  // Rebuild by replacing this owner under DocumentMutation, never by changing
  // a published frame's pixels. Evaluations and Source publications share it.
  ImageValue preview = std::make_shared<Image>();
  std::string path, status = "Open an image. Source is fed to the plugin as scene-linear.";
  // If a sidecar exists but cannot be safely read, never overwrite it on
  // automatic image switching. Reopening after the file is fixed/removed
  // clears this protection.
  std::string sidecarWriteBlockedPath;
  bool isPhotoProtected() const { return !path.empty() && sidecarWriteBlockedPath == path; }
  // Control-thread presentation only. Save eligibility always uses path and
  // protection, never this text; render/export status cannot erase it.
  std::string persistenceWarning;
  std::string photoMarkWarning;
  // Current-document presentation; Unknown for no photo or protected opening.
  // Filmstrip entries retain separate folder snapshots for filtering.
  std::optional<PhotoMark> currentPhotoMark;
  PersistPositions nodePositions;
  GradeHistory history;
  std::optional<ui::ParameterGesture> parameterGesture;
  ui::PreviewInteraction previewInteraction;
  std::optional<ui::PreviewHeldAdjustment> previewHeldAdjustment;
  // Colour state is read by the render worker and written by the UI/document
  // thread. Guard snapshots/updates so gamut+gamma pairs remain coherent.
  mutable std::mutex colorMutex;

  // Canonical colour state. inputEncoding describes the pixels actually in
  // memory, independent of the file's original tag. inputIsRaw is determined
  // by the decoder that successfully opened the current source.
  ColorEncoding inputEncoding{RgbGamut::Rec2020, TransferFunction::Linear};
  bool inputIsRaw = false;

  // Global default preference for RAWs that do not yet have an explicit
  // per-image setting. Sidecars may override the current image without changing
  // this default. Photo controls never change it.
  ColorEncoding rawWorkingEncoding{RgbGamut::Rec2020, TransferFunction::Linear};
  ColorEncoding photoRawWorkingEncoding{RgbGamut::Rec2020, TransferFunction::Linear};
  ColorEncoding defaultOutputEncoding{RgbGamut::Rec709, TransferFunction::SRGB};

  // Explicit output tag. It is never inferred from processors or automatically
  // changed by the CST.
  ColorEncoding outputEncoding{RgbGamut::Rec709, TransferFunction::SRGB};
  int exportFormat = 1;  // JPEG
  int jpegQuality = 92;
  struct ExportDialog {
    bool open = false;
    ExportScope scope = ExportScope::Current;
    ExistingExport existing = ExistingExport::Skip;
    std::string destination;
    std::string error;
    std::unique_ptr<ExportSession> session;
  } exportDialog;
  int previewRes = 1;  // 1080p
  bool showRight = true;
  bool showNodes = true;
  NodesView nodesView = NodesView::List;
  ui::GraphCanvasState graphCanvas;
  // Fallback DockBuilder sizes when the global ImGui layout has no dock node.
  float rightW = 420.0f;
  char paramFilter[128] = {};
  char pluginFilter[128] = {};
  DirectoryDiscovery ctlScriptDiscovery;
  float previewZoom = 1.0f;  // 1 = fit in view
  int themeIndex = 2;        // Photoshop
  float previewPanX = 0.0f;
  float previewPanY = 0.0f;
  // One graph storage, including the primary Source. Source uses full/preview
  // above for the current document image; it owns no second pixel copy.
  std::vector<Node> nodes;
  NodeId primarySource{"source"};
  OutputRef documentOutput{primarySource, ports::image};
  // UI identity only; Output has no NodeId and selection is never persisted.
  InspectorSelection selection;
  std::optional<NodeId> selectedNodeId() const {
    if (const auto *id = std::get_if<NodeId>(&selection)) return *id;
    return std::nullopt;
  }
  bool outputSelected() const { return std::holds_alternative<InspectorEndpoint>(selection); }

  std::string folderDir;
  std::string presetDirectory;
  std::string defaultPreset;
  bool showPresetPanel = false;
  ui::PresetPanelState presetPanel;
  std::string ctlScriptsDirectory;
  std::string preferencesWarning;
  std::optional<ui::KeyboardBindings> keyboardBindings;
  // A preview requested by an earlier step can publish status after a failure.
  std::string shortcutFailure;
  struct SettingsWindow {
    bool open = false;
    std::string presetFeedback;
    std::vector<std::string> defaultPresetChoices;
    std::string defaultPresetFeedback;
    bool defaultPresetScanError = false;
    std::string ctlScriptsFeedback;
    ImGuiKeyChord shortcutBeingEdited = 0;
    ui::KeyboardBinding draftBinding{};
    bool recordingShortcut = false;
    std::string shortcutFeedback;
  } settingsWindow;
  std::vector<FilmstripEntry> filmstrip;
  int filmstripIndex = -1;  // Photograph open in the editor, independent of selection.
  // Transient UI-thread identities, using the paths already owned by filmstrip.
  std::unordered_set<std::string> filmstripSelection;
  std::string filmstripAnchor;
  bool showFilmstrip = true;
  float filmstripH = 96.0f;
  int filmstripTab = 0;  // 0=All, 1=RAW, 2=Compressed
  std::optional<PhotoMark> filmstripMarkFilter;  // disengaged = All
  bool showAbout = false;

  // The thumbnail worker exchanges jobs/results under thumbMutex; GL textures
  // and filmstrip entries stay on the UI thread. runApp joins it before teardown.
  std::atomic<int> filmstripGen{0};
  std::atomic<int> filmstripThumbEdge{256};  // snapped long-edge cap (see kFilmstripThumbEdges)
  int thumbLruTick = 0;
  std::thread thumbThread;
  std::mutex thumbMutex;
  std::condition_variable thumbCv;
  std::deque<std::string> thumbQueue;
  std::unordered_set<std::string> thumbQueued;
  std::deque<ThumbReady> thumbReady;

  std::string pendingFolderDir;
  bool themeApplyPending = false;

  // Application/thumbnail intent is independent of renderer shutdown.
  std::atomic<bool> quit{false};
  // Presentation storage: only display_detail/pumpDisplayUpload publish/consume.
  struct { int w = 0, h = 0; } display;  // Presentation dimensions, not a second raster.
  struct PreviewPublication {
    int generation = 0;
    uint64_t demand = 0; // Accepted Preview demand captured at dispatch, independent of cancellation.
    std::shared_ptr<const OutputRef> request;  // Retained even if error reporting cannot allocate.
    EvaluationResult result;
    std::optional<EvaluationResult> overlayMask; // Same evaluation/request as the document Image.
  } processed{0, 0, {}, EvaluationResult{{primarySource, ports::image}}};
  // UI-thread upload identity only. Placements stay in the evaluated result;
  // input must not pair a newer CPU publication with an older texture.
  int textureGeneration = -1;
  std::shared_ptr<const OutputRef> textureRequest;
  std::vector<unsigned char> displayRGBA;  // sRGB8 top-down, ready for GL upload
  std::mutex displayMutex;
  bool displayDirty = false;

  std::mutex statusMutex;
  uint64_t statusRevision = 0; // Protected with the message; recovery must not replace a newer message.
  std::optional<uint64_t> setStatus(const std::string &s, std::optional<uint64_t> expectedRevision = std::nullopt) {
    std::lock_guard<std::mutex> lock(statusMutex);
    if (expectedRevision && *expectedRevision != statusRevision) return std::nullopt;
    status = s;
    return ++statusRevision;
  }
  void clearStatus(const char *message, uint64_t expectedRevision) {
    std::lock_guard<std::mutex> lock(statusMutex);
    if (expectedRevision == statusRevision && status == message) {
      status.clear();
      ++statusRevision;
    }
  }
  std::string getStatus() {
    std::lock_guard<std::mutex> lock(statusMutex);
    return status;
  }
  uint64_t getStatusRevision() {
    std::lock_guard<std::mutex> lock(statusMutex);
    return statusRevision;
  }
  // Declared last as a second lifetime safeguard; explicit destruction above
  // remains authoritative if future App members are added after this one.
  RenderRuntime renderer{*this};
};
