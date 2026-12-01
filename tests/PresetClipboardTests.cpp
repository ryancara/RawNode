#include "PresetClipboardTests.h"

#include "NodeGraph.h"
#include "GraphCommands.h"
#include "GraphEvaluator.h"
#include "GraphValidation.h"
#include "GraphPersistenceTestAccess.h"
#include "GraphDepthFixtures.h"
#include "RenderRuntimeTestAccess.h"
#include "persist/DocumentActionsPriv.h"
#include "ui/Filmstrip.h"
#include "ui/UiContext.h"
#include "imgui.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) { \
  std::fprintf(stderr, "preset/clipboard check failed at line %d: %s\n", __LINE__, #expression); return false; \
} } while (false)

namespace {
namespace fs = std::filesystem;
struct Files {
  fs::path dir = fs::temp_directory_path() / ("rawnode-transfers-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Files() { fs::create_directories(dir); }
  ~Files() { std::error_code error; fs::remove_all(dir, error); }
  std::string path(const char *name) const { return (dir / name).string(); }
};
struct Clipboard {
  ImGuiContext *previous = ImGui::GetCurrentContext();
  ImGuiContext *context = ImGui::CreateContext();
  std::string text = "original clipboard";
  RenderRuntime *runtime = nullptr;
  bool wroteUnderOwnership = false;
  Clipboard() {
    auto &platform = ImGui::GetPlatformIO();
    platform.Platform_ClipboardUserData = this;
    platform.Platform_GetClipboardTextFn = [](ImGuiContext *) {
      return static_cast<Clipboard *>(ImGui::GetPlatformIO().Platform_ClipboardUserData)->text.c_str();
    };
    platform.Platform_SetClipboardTextFn = [](ImGuiContext *, const char *value) {
      auto &clipboard = *static_cast<Clipboard *>(ImGui::GetPlatformIO().Platform_ClipboardUserData);
      if (clipboard.runtime)
        clipboard.wroteUnderOwnership |= RenderRuntimeTestAccess::snapshot(*clipboard.runtime).mutationDepth != 0;
      clipboard.text = value;
    };
  }
  ~Clipboard() { ImGui::DestroyContext(context); ImGui::SetCurrentContext(previous); }
};
void write(const std::string &path, const std::string &text) {
  std::ofstream out(path, std::ios::binary); out << text;
  if (!out.good()) throw std::runtime_error("Could not write fixture");
}
std::string bytes(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}
OutputRef image(const std::string &id) { return {NodeId{id}, ports::image}; }
const std::string source = R"({"id":"camera","kind":"source"})";
const std::string color = R"("color":{"rawWorking":{"colorSpace":"rec2020","gamma":"linear"},"output":{"colorSpace":"display-p3","gamma":"srgb"}})";
std::string file(const std::string &nodes, const std::string &output = "camera", const std::string &extra = "") {
  return "{\"format\":\"rawnode\",\"version\":1,\"metadata\": { \"mark\" : \"pick\" },\"grade\":{" + color +
      ",\"graph\":{\"primarySource\":\"camera\",\"documentOutput\":{\"node\":\"" + output +
      "\",\"port\":\"image\"},\"nodes\":[" + nodes + "]}" + extra + "}}";
}
std::string processor(const std::string &id, const std::string &upstream, const std::string &exposure = "1") {
  return "{\"id\":\"" + id + "\",\"kind\":\"image-processor\",\"backend\":\"native\","
      "\"identifier\":\"rawnode.native.exposure\",\"enabled\":true,\"params\":{\"exposure\":" + exposure +
      "},\"inputs\":{\"image\":{\"node\":\"" + upstream + "\",\"port\":\"image\"}}}";
}
PersistGrade grade(const std::string &json, bool testOperations = false) {
  PersistFile parsed; std::string error;
  if (!(testOperations ? GraphPersistenceTestAccess::decode(json, parsed, error) : decodeGraphFile(json, parsed, error)) || !parsed.grade)
    throw std::runtime_error(error);
  return *parsed.grade;
}
const PersistNode &record(const PersistGrade &grade, const std::string &id) {
  for (const auto &node : grade.graph.nodes) if (node.id == id) return node;
  throw std::runtime_error("Missing expected record");
}
std::string payload(App &app) {
  PersistGrade current; std::string json, error;
  if (!captureGrade(app, current) || !encodeTransferPayload(current, json, error)) throw std::runtime_error(error);
  return json;
}
bool hasPosition(const App &app, const std::string &id, double x, double y) {
  const auto found = app.nodePositions.find(id);
  return found != app.nodePositions.end() && found->second.x == x && found->second.y == y;
}

bool strengthClipboard() {
  Clipboard clipboard; App app;
  CHECK(addNativeExposureNode(app)); const auto id = *app.selectedNodeId();
  CHECK(setNodeStrength(app, id, .375));
  CHECK(copySelectedNode(app) && pasteFromClipboard(app));
  CHECK(selectedNode(app)->id != id && selectedNode(app)->strength == .375);
  CHECK(copyGrade(app));
  CHECK(setNodeStrength(app, id, .25));
  CHECK(pasteFromClipboard(app) && findNode(app, id)->strength == .375);
  return true;
}

bool excessiveDepthTransfers() {
  Files files; Clipboard clipboard; App app;
  CHECK(addNativeExposureNode(app));
  const auto selected = app.selectedNodeId();
  app.nodePositions[selected->value] = {17, -5};
  CHECK(setNodeParameterValue(app, *selected, "exposure", 1.25));
  app.paramFilter[0] = 'e';
  const auto before = payload(app);
  const auto *processor = findNode(app, *selected)->processor.get();
  const auto epoch = RenderRuntimeTestAccess::snapshot(app.renderer).epoch;
  const auto path = files.path("deep.rawnode.json");
  const auto unsafeJson = depth_test::fileJson(kMaxGraphDependencyDepth + 1);
  write(path, unsafeJson);
  PersistGrade incoming = grade(depth_test::fileJson(kMaxGraphDependencyDepth));
  std::string error;
  CHECK(!loadPresetFile(path, incoming, error));
  CHECK(depth_test::depthError(error) && incoming.graph.nodes.size() == kMaxGraphDependencyDepth);
  auto extra = incoming.graph.nodes.back(); extra.id = "extra";
  extra.inputs.at(ports::image) = incoming.graph.documentOutput;
  incoming.graph.documentOutput = image("extra"); incoming.graph.nodes.push_back(std::move(extra));
  CHECK(!applyGrade(app, incoming) && depth_test::depthError(app.getStatus()));
  CHECK(!appendGrade(app, incoming) && depth_test::depthError(app.getStatus()));
  for (const auto &text : {
       "{\"format\":\"rawnode-transfer\",\"version\":2,\"kind\":\"grade\",\"grade\":" +
           depth_test::gradeJson(kMaxGraphDependencyDepth + 1) + "}",
       "{\"format\":\"rawnode-transfer\",\"version\":2,\"kind\":\"fragment\",\"nodes\":[" +
           depth_test::nodesJson(kMaxGraphDependencyDepth + 1, true) + "]}"}) {
    clipboard.text = text;
    CHECK(!pasteFromClipboard(app) && depth_test::depthError(app.getStatus()));
    CHECK(clipboard.text == text);
  }
  // captureGrade() itself owns a read-only mutation, so observe refusal demand
  // before using payload() to compare the complete saved document.
  CHECK(RenderRuntimeTestAccess::snapshot(app.renderer).epoch == epoch && bytes(path) == unsafeJson);
  CHECK(payload(app) == before && app.selectedNodeId() == selected && app.paramFilter[0] == 'e');
  CHECK(findNode(app, *selected)->processor.get() == processor);
  // Individually valid input must also be rejected before ownership changes
  // when attachment would make the destination exceed the limit.
  App boundary;
  CHECK(applyGrade(boundary, grade(depth_test::fileJson(kMaxGraphDependencyDepth))));
  const auto boundaryBefore = payload(boundary);
  const auto boundaryEpoch = RenderRuntimeTestAccess::snapshot(boundary.renderer).epoch;
  CHECK(!appendGrade(boundary, grade(depth_test::fileJson(2))));
  CHECK(depth_test::depthError(boundary.getStatus()));
  clipboard.text = "{\"format\":\"rawnode-transfer\",\"version\":2,\"kind\":\"fragment\",\"nodes\":[" +
      depth_test::nodesJson(1, true) + "]}";
  CHECK(!pasteFromClipboard(boundary) && depth_test::depthError(boundary.getStatus()));
  CHECK(RenderRuntimeTestAccess::snapshot(boundary.renderer).epoch == boundaryEpoch && payload(boundary) == boundaryBefore);
  return true;
}

bool completePresetsAndOverwrite() {
  Files files; Clipboard clipboard;
  App app;
  app.nodePositions[app.primarySource.value] = {-10.5, 8};
  const auto path = files.path("preset.rawnode.json");
  CHECK(savePreset(app, path) && copyGrade(app)); // Editable Source-only grade.
  const struct {
    const char *chosen;
    const char *saved;
  } presetNames[] = {
    {"Portra 400", "Portra 400.rawnode.json"},
    {"Portra 400 v1.5", "Portra 400 v1.5.rawnode.json"},
    {"Portra.RAWNODE.JSON", "Portra.RAWNODE.JSON"},
    {"Look.RawNode.Json", "Look.RawNode.Json"},
    {"Look.json", "Look.json.rawnode.json"},
  };
  for (const auto &name : presetNames) {
    CHECK(savePresetDialog(app, files.path(name.chosen)) && fs::exists(files.path(name.saved)));
  }
  PersistFile saved; std::string error;
  CHECK(readGraphSidecar(path, saved, error) == SidecarReadStatus::Loaded && saved.grade && !saved.metadataJson);
  CHECK(saved.grade->graph.nodes.size() == 1 && saved.grade->positions.at(app.primarySource.value).x == -10.5);
  PersistTransfer transfer;
  CHECK(decodeTransferPayload(clipboard.text, transfer, error) && std::get<PersistGrade>(transfer).graph.nodes.size() == 1);
  const auto original = bytes(path);
  int confirmations = 0;
  CHECK(!savePreset(app, path, [&](const auto &destination) { ++confirmations; return destination != path; }));
  CHECK(confirmations == 1 && bytes(path) == original);
  const std::string missing = R"({"id":"opaque","kind":"image-processor","backend":"future","identifier":"future.node","label":"Opaque","enabled":false,"params":{"opaque":{"n":9007199254740993,"curve":[0,0.12345678901234567890123456789],"text":"\u03bb"}},"inputs":{"image":{"node":"a","port":"image"}}})";
  const auto incoming = grade(file(missing + ',' + processor("branch", "a", "-2") + ',' + source + ',' + processor("a", "camera"),
                                  "opaque", R"(,"positions":{"camera":{"x":1,"y":2},"opaque":{"x":3.25,"y":-4}})"));
  CHECK(applyGrade(app, incoming));
  auto destinationFile = file(source);
  destinationFile.replace(destinationFile.find("pick"), 4, "reject");
  write(path, destinationFile);
  const auto metadata = std::string("{ \"mark\" : \"reject\" }");
  CHECK(savePreset(app, path, [&](const auto &destination) { ++confirmations; return destination == path; }));
  CHECK(confirmations == 2 && readGraphSidecar(path, saved, error) == SidecarReadStatus::Loaded);
  CHECK(saved.metadataJson == metadata && saved.grade->graph.nodes.size() == 4);
  CHECK(record(*saved.grade, "opaque").paramsJson == record(incoming, "opaque").paramsJson);
  CHECK(!record(*saved.grade, "opaque").enabled && record(*saved.grade, "branch").inputs.at(ports::image) == image("a"));
  CHECK(saved.grade->positions.at("opaque").x == 3.25 && record(*saved.grade, "a").inputs.at(ports::image) == image("camera"));
  CHECK(copySelectedNode(app) == false); // Replace clears selection.
  CHECK(selectNode(app, NodeId{"branch"}) && copySelectedNode(app)); // Branch capture has no paste restriction.
  CHECK(copyGrade(app));
  CHECK(decodeTransferPayload(clipboard.text, transfer, error) && std::get<PersistGrade>(transfer).graph.nodes.size() == 4);

  const auto before = bytes(path);
  for (auto fault : {persist_detail::FileFault::TempCreate, persist_detail::FileFault::Write,
                    persist_detail::FileFault::Flush, persist_detail::FileFault::Close, persist_detail::FileFault::Replace}) {
    document_detail::ActionTestOptions options; options.beforeSave = [=] { return fault; };
    CHECK(!document_detail::savePreset(app, path, [](const auto &) { return true; }, options));
    CHECK(bytes(path) == before);
  }
  for (const auto &protectedBytes : {std::string("invalid"), std::string(R"({"format":"rawnode","version":999})")}) {
    write(path, protectedBytes);
    CHECK(!savePreset(app, path, [](const auto &) { return true; }) && bytes(path) == protectedBytes);
  }
  const auto legacyPhoto = files.path("legacy.nef");
  write(legacyInputSidecarPath(legacyPhoto), "legacy bytes");
  CHECK(!savePreset(app, inputSidecarPath(legacyPhoto), [](const auto &) { return true; }));
  CHECK(!fs::exists(inputSidecarPath(legacyPhoto)) && bytes(legacyInputSidecarPath(legacyPhoto)) == "legacy bytes");
  write(path, R"({"format":"rawnode","version":1,"metadata":{"mark":"reject"}})");
  PersistGrade untouched = incoming;
  CHECK(!loadPresetFile(path, untouched, error) && untouched.graph.nodes.size() == 4);
  return true;
}

bool replaceAndProtection() {
  Files files; Clipboard clipboard; App app;
  app.path = files.path("destination.tif");
  app.full = {{0.25f, -0.5f, 2, 0.75f}, 1, 1};
  app.preview = std::make_shared<Image>(app.full);
  // Raster pixels have an actual encoding independent of the stored RAW pair.
  const ColorEncoding rasterEncoding{RgbGamut::ACES_AP1, TransferFunction::Linear};
  app.inputIsRaw = false;
  app.inputEncoding = rasterEncoding;
  CHECK(addNativeExposureNode(app));
  app.nodePositions[app.nodes[1].id.value] = {100,200};
  app.rawWorkingEncoding = {RgbGamut::ACES_AP0, TransferFunction::Linear};
  app.defaultOutputEncoding = {RgbGamut::ACES_AP1, TransferFunction::Linear};
  const auto defaults = app.rawWorkingEncoding, outputDefault = app.defaultOutputEncoding;
  write(inputSidecarPath(app.path), file(source));
  const auto metadataBytes = bytes(inputSidecarPath(app.path));
  auto incoming = grade(file(processor("b", "a", "2") + ',' + source + ',' + processor("a", "camera"), "b",
                             R"(,"positions":{"a":{"x":4,"y":8}})"));
  const auto preview = app.preview; const auto pixels = app.full.px.data();
  static int rasterDecodeCalls;
  rasterDecodeCalls = 0;
  document_detail::ActionTestOptions options;
  options.decode = [](const std::string &, Image &, ColorEncoding &, bool &, ColorEncoding) {
    ++rasterDecodeCalls;
    return false;
  };
  CHECK(document_detail::applyGrade(app, incoming, options) && app.primarySource == NodeId{"camera"} && app.documentOutput == image("b"));
  CHECK(app.preview == preview && app.full.px.data() == pixels && app.path == files.path("destination.tif"));
  CHECK(rasterDecodeCalls == 0 && !app.inputIsRaw && app.inputEncoding == rasterEncoding);
  CHECK(app.nodePositions.size() == 1 && hasPosition(app, "a", 4, 8));
  CHECK(app.photoRawWorkingEncoding == (ColorEncoding{RgbGamut::Rec2020, TransferFunction::Linear}));
  CHECK(app.outputEncoding == (ColorEncoding{RgbGamut::DisplayP3, TransferFunction::SRGB}));
  CHECK(app.rawWorkingEncoding == defaults && app.defaultOutputEncoding == outputDefault && bytes(inputSidecarPath(app.path)) == metadataBytes);
  const auto before = payload(app); const auto processor = findNode(app, NodeId{"a"})->processor.get();
  incoming.graph.nodes[0].inputs.at(ports::image) = image("missing");
  CHECK(!applyGrade(app, incoming) && payload(app) == before && findNode(app, NodeId{"a"})->processor.get() == processor);
  CHECK(applyGrade(app, grade(file(source))) && app.nodePositions.empty() && app.nodes.size() == 1);
  CHECK(copyGrade(app));
  app.sidecarWriteBlockedPath = app.path;
  const auto clipboardBefore = clipboard.text;
  PersistGrade capture;
  CHECK(!captureGrade(app, capture) && !copyGrade(app) && !pasteFromClipboard(app));
  CHECK(!savePreset(app, files.path("forbidden.rawnode.json")) && !applyGrade(app, grade(file(source))));
  CHECK(!appendGrade(app, grade(file(source))) && clipboard.text == clipboardBefore && app.nodes.size() == 1);
  return true;
}

bool linearAppendAndRejection() {
  Files files; App app;
  const auto destination = grade(file(processor("end", "start", "-1") + ',' + processor("branch", "start", "3") + ',' +
                                    source + ',' + processor("start", "camera", "1"), "end",
                                    R"(,"positions":{"start":{"x":10,"y":20},"branch":{"x":30,"y":40}})"));
  CHECK(applyGrade(app, destination));
  app.path = files.path("destination.nef");
  write(inputSidecarPath(app.path), file(source));
  const auto sidecar = bytes(inputSidecarPath(app.path));
  const auto raw = app.photoRawWorkingEncoding, output = app.outputEncoding;
  auto incoming = grade(file(processor("tail", "entry", "2") + ',' + source + ',' + processor("entry", "camera", "-2"), "tail",
                             R"(,"positions":{"camera":{"x":999,"y":999},"entry":{"x":-2,"y":-3},"tail":{"x":7,"y":9}})"));
  // Incoming colours are intentionally different and must not change destination.
  incoming.color = {"aces-ap1", "srgb", "rec709", "linear"};
  CHECK(appendGrade(app, incoming, NodeId{"start"}) && app.nodes.size() == 6 && app.documentOutput == image("end"));
  const auto tail = findNode(app, NodeId{"end"})->fixedInputs.at(ports::image)->nodeId;
  const auto entry = findNode(app, tail)->fixedInputs.at(ports::image)->nodeId;
  CHECK(tail != NodeId{"tail"} && entry != NodeId{"entry"} && tail != entry);
  CHECK(findNode(app, entry)->fixedInputs.at(ports::image) == image("start"));
  CHECK(findNode(app, NodeId{"branch"})->fixedInputs.at(ports::image) == image("start"));
  CHECK(findNode(app, NodeId{"start"})->fixedInputs.at(ports::image) == image("camera"));
  CHECK(app.nodePositions.size() == 4 && hasPosition(app, entry.value, -2,-3) && hasPosition(app, tail.value, 7,9));
  CHECK(hasPosition(app, "start", 10,20) && hasPosition(app, "branch", 30,40));
  CHECK(app.photoRawWorkingEncoding == raw && app.outputEncoding == output && bytes(inputSidecarPath(app.path)) == sidecar);
  const auto before = payload(app); const auto epoch = RenderRuntimeTestAccess::snapshot(app.renderer).epoch;
  CHECK(appendGrade(app, grade(file(source))));
  CHECK(RenderRuntimeTestAccess::snapshot(app.renderer).epoch == epoch && payload(app) == before);
  CHECK(!appendGrade(app, incoming, NodeId{"stale"}) && payload(app) == before);
  CHECK(!appendGrade(app, incoming, NodeId{"branch"}) && payload(app) == before);
  CHECK(!appendGrade(app, destination) && payload(app) == before); // Incoming branch.
  auto invalid = incoming;
  invalid.positions["entry"].x = std::numeric_limits<double>::infinity();
  CHECK(!appendGrade(app, invalid) && payload(app) == before);
  invalid = incoming; invalid.graph.nodes[0].inputs.at(ports::image) = image("stale");
  CHECK(!appendGrade(app, invalid) && payload(app) == before);
  invalid = incoming;
  invalid.graph.nodes[0].paramsJson["exposure"] = "\"wrong parameter type\"";
  // Storage is shuffled: entry is constructed successfully, then tail fails.
  CHECK(!appendGrade(app, invalid) && payload(app) == before);
  PersistFragment failedBatch{{invalid.graph.nodes[2], invalid.graph.nodes[0]}, {}};
  failedBatch.nodes[0].inputs.at(ports::image).reset();
  CHECK(!pasteFragment(app, failedBatch, NodeId{"start"}) && payload(app) == before);
  CHECK(appendGrade(app, incoming) && app.nodes.size() == 8);
  const auto appendedTail = app.documentOutput.nodeId;
  const auto appendedEntry = findNode(app, appendedTail)->fixedInputs.at(ports::image)->nodeId;
  CHECK(findNode(app, appendedEntry)->fixedInputs.at(ports::image) == image("end"));
  CHECK(appendedTail != tail && appendedEntry != entry && app.nodePositions.size() == 6);
  CHECK(destroyNode(app, appendedTail) && !app.nodePositions.count(appendedTail.value));
  // A disconnected destination spine has no insertion point.
  CHECK(graph::disconnect(app, {NodeId{"end"}, std::nullopt, ports::image}).ok());
  const auto disconnected = payload(app);
  CHECK(!appendGrade(app, incoming) && payload(app) == disconnected);
  return true;
}

bool insertAfterSelectedFinalNode() {
  Clipboard clipboard;
  const auto destination = grade(file(processor("end", "start", "-1") + ',' + processor("branch", "start", "3") + ',' +
                                     source + ',' + processor("start", "camera", "1"), "end"));
  const auto incoming = grade(file(processor("tail", "entry", "-1") + ',' + source + ',' + processor("entry", "camera", "2"), "tail"));
  for (bool paste : {false, true}) {
    App app;
    CHECK(applyGrade(app, destination) && selectNode(app, NodeId{"end"}));
    auto pixels = std::make_shared<Image>();
    pixels->w = pixels->h = 1;
    pixels->px = {0.25f, -0.5f, 2.0f, 0.75f};
    std::map<std::string, const Processor *> processors;
    for (const auto &node : app.nodes) processors.emplace(node.id.value, node.processor.get());
    if (paste) {
      PersistFragment fragment{{record(incoming, "entry"), record(incoming, "tail")}, {}};
      fragment.nodes.front().inputs.at(ports::image).reset();
      std::string error;
      CHECK(encodeTransferPayload(fragment, clipboard.text, error) && pasteFromClipboard(app));
    } else CHECK(appendGrade(app, incoming, app.selectedNodeId()));
    CHECK(app.nodes.size() == 6 && app.selectedNodeId() && app.documentOutput == (OutputRef{*app.selectedNodeId(), ports::image}));
    const auto tail = app.documentOutput.nodeId;
    CHECK(tail != NodeId{"end"});
    const auto *tailNode = findNode(app, tail);
    CHECK(tailNode && tailNode->fixedInputs.at(ports::image));
    const auto entry = tailNode->fixedInputs.at(ports::image)->nodeId;
    CHECK(entry != NodeId{"end"} && findNode(app, entry)->fixedInputs.at(ports::image) == image("end"));
    PersistGrade after;
    CHECK(captureGrade(app, after));
    for (const auto &saved : destination.graph.nodes) {
      const auto &retained = record(after, saved.id);
      CHECK(retained.operation == saved.operation && retained.inputs == saved.inputs && retained.enabled == saved.enabled);
      CHECK(retained.paramsJson == saved.paramsJson && retained.identifier == saved.identifier);
      CHECK(findNode(app, NodeId{saved.id})->processor.get() == processors.at(saved.id));
    }
    const auto result = evaluateGraph({app.nodes, app.primarySource, app.documentOutput}, app.documentOutput,
                                      {EvaluationPurpose::Preview, 1, 1, 1, 1}, pixels);
    CHECK(result.state == EvaluationState::Available);
    const auto rendered = std::get<ImageValue>(result.value);
    // Destination +1/-1 EV cancels. Both incoming +2/-1 EV processors
    // must contribute: skipping either yields a different power-of-two result.
    CHECK(rendered && rendered->px == std::vector<float>({0.5f, -1.0f, 4.0f, 0.75f}));
  }
  return true;
}

bool endpointSelectionAppendsThroughActions() {
  Files files; Clipboard clipboard;
  const auto destination = grade(file(processor("end", "start", "-1") + ',' + processor("branch", "start", "3") + ',' +
                                     source + ',' + processor("start", "camera", "1"), "end"));
  const auto preset = files.path("linear.rawnode.json");
  write(preset, file(processor("tail", "entry", "-1") + ',' + source + ',' + processor("entry", "camera", "2"), "tail"));
  for (bool output : {false, true}) {
    for (bool paste : {true, false}) {
      App app;
      CHECK(applyGrade(app, destination));
      if (paste) {
        CHECK(selectNode(app, NodeId{"start"}) && copySelectedNode(app));
      }
      if (output) selectOutput(app);
      else CHECK(selectNode(app, app.primarySource));
      // Exercise the menu/shortcut anchor decision, rather than supplying an
      // already-filtered anchor directly to the lower-level graph command.
      CHECK(paste ? pasteFromClipboard(app) : loadPresetDialog(app, true, preset));
      CHECK(app.nodes.size() == (paste ? 5 : 6) && app.selectedNodeId());
      const auto tail = *app.selectedNodeId();
      CHECK(app.documentOutput == (OutputRef{tail, ports::image}) && tail != NodeId{"end"});
      const auto *tailNode = findNode(app, tail);
      CHECK(tailNode && tailNode->fixedInputs.at(ports::image));
      if (paste) {
        CHECK(tailNode->fixedInputs.at(ports::image) == image("end"));
      } else {
        const auto entry = tailNode->fixedInputs.at(ports::image)->nodeId;
        CHECK(entry != tail && entry != NodeId{"end"});
        CHECK(findNode(app, entry) && findNode(app, entry)->fixedInputs.at(ports::image) == image("end"));
      }
      PersistGrade after;
      CHECK(captureGrade(app, after));
      for (const auto &saved : destination.graph.nodes) {
        const auto &retained = record(after, saved.id);
        CHECK(retained.inputs == saved.inputs && retained.operation == saved.operation);
        CHECK(retained.paramsJson == saved.paramsJson && retained.enabled == saved.enabled);
      }
      CHECK(graphStructureError({app.nodes, app.primarySource, app.documentOutput}).empty());
    }
  }
  return true;
}

bool presetPanelDiscoveryAndRefresh() {
  Files files;
  App app;
  auto &panel = app.presetPanel;
  panel.updateListing(true, app.presetDirectory);
  CHECK(panel.contents.empty() && panel.feedback.find("Settings") != std::string::npos);
  app.presetDirectory = (files.dir / "presets").u8string();
  panel.updateListing(true, app.presetDirectory);
  CHECK(panel.contents.empty() && panel.feedback.find("could not be found") != std::string::npos);

  const auto root = fs::u8path(app.presetDirectory);
  fs::create_directory(root);
  panel.updateListing(true, app.presetDirectory, true);
  CHECK(panel.contents.empty() && panel.feedback == "No presets found.");

  fs::create_directories(root / "a" / "nested");
  fs::create_directory(root / "b");
  fs::create_directory(root / "empty.rawnode.json");
  for (const auto *name : {"Z.RAWNODE.JSON", "a.rawnode.json", "ignored.json", "backup.rawnode.json.bak",
                           "a/nested/look.RawNode.Json", "b/look.RawNode.Json", "empty.rawnode.json/unrelated.txt"}) {
    // Discovery uses the filename alone. Decoding will reject these fixtures.
    CHECK(bool(std::ofstream(root / name) << "Invalid preset fixture\n"));
  }
  panel.updateListing(true, app.presetDirectory);
  CHECK(panel.contents.empty());
  panel.updateListing(true, app.presetDirectory, true);
  CHECK(panel.feedback.empty());
  CHECK((panel.contents.files == std::vector<fs::path>{root / "a.rawnode.json", root / "Z.RAWNODE.JSON"}));
  const auto &folders = panel.contents.folders;
  CHECK(folders.size() == 2 && folders[0].path == root / "a" && folders[1].path == root / "b");
  CHECK(folders[0].files.empty() && folders[0].folders.size() == 1);
  CHECK(folders[0].folders[0].files == std::vector<fs::path>{root / "a" / "nested" / "look.RawNode.Json"});
  CHECK(folders[1].files == std::vector<fs::path>{root / "b" / "look.RawNode.Json"});

  panel.selectedPath = panel.contents.files.front();
  panel.updateListing(true, app.presetDirectory, true);
  CHECK(panel.selectedPath.empty());

  panel.selectedPath = root / "Z.RAWNODE.JSON";
  fs::remove(panel.selectedPath);
  panel.updateListing(true, app.presetDirectory);
  CHECK(panel.contents.files.size() == 2 && panel.selectedPath == root / "Z.RAWNODE.JSON");
  panel.updateListing(false, app.presetDirectory);
  panel.updateListing(true, app.presetDirectory);
  CHECK(panel.contents.files == std::vector<fs::path>{root / "a.rawnode.json"} && panel.selectedPath.empty());
  panel.selectedPath = panel.contents.files.front();

  app.presetDirectory = (root / "b").u8string();
  panel.updateListing(true, app.presetDirectory);
  CHECK(panel.contents.folders.empty() && panel.selectedPath.empty());
  CHECK(panel.contents.files == std::vector<fs::path>{root / "b" / "look.RawNode.Json"});
  return true;
}

bool discoveredPresetThroughActions() {
  Files files;
  const auto folder = files.dir / "looks";
  fs::create_directory(folder);
  const auto preset = folder / "warm.RawNode.Json";
  CHECK(bool(std::ofstream(preset) << file(source + ',' + processor("exposure", "camera"), "exposure")));

  App app;
  app.presetPanel.updateListing(true, files.dir.u8string());
  const auto &folders = app.presetPanel.contents.folders;
  CHECK(folders.size() == 1 && folders[0].files.size() == 1);
  app.presetPanel.selectedPath = folders[0].files.front();
  const auto path = app.presetPanel.selectedPath.u8string();
  CHECK(path == preset.u8string() && app.nodes.size() == 1);
  CHECK(loadPresetDialog(app, false, path) && app.nodes.size() == 2);
  CHECK(app.documentOutput == image("exposure"));
  CHECK(loadPresetDialog(app, true, path) && app.nodes.size() == 3);
  CHECK(app.documentOutput != image("exposure") && findNode(app, NodeId{"exposure"}));

  const auto before = payload(app);
  fs::remove(preset);
  CHECK(!loadPresetDialog(app, false, path));
  CHECK(app.getStatus().find("Preset does not exist") != std::string::npos && payload(app) == before);
  return true;
}

bool rejectIncomingOffSpineConsumer() {
  App app;
  const auto destination = grade(file(processor("end", "start", "-1") + ',' + processor("branch", "start", "3") + ',' +
                                     source + ',' + processor("start", "camera", "1"), "end",
                                     R"(,"positions":{"start":{"x":10,"y":20},"branch":{"x":30,"y":40}})"));
  CHECK(applyGrade(app, destination) && selectNode(app, NodeId{"end"}));
  app.paramFilter[0] = 'e';
  const auto before = payload(app);
  const auto selection = app.selectedNodeId();
  const auto inputEncoding = app.inputEncoding;
  const auto rawDefault = app.rawWorkingEncoding, outputDefault = app.defaultOutputEncoding;
  const auto epoch = RenderRuntimeTestAccess::snapshot(app.renderer).epoch;
  std::map<std::string, const Processor *> processors;
  for (const auto &node : app.nodes) processors.emplace(node.id.value, node.processor.get());
  // b consumes a, but Output is a: dropping the full-node-coverage check
  // would incorrectly append both nodes as if b were part of the saved spine.
  const auto incoming = grade(R"({"format":"rawnode","version":1,"grade":{
    "color":{"rawWorking":{"colorSpace":"aces-ap1","gamma":"srgb"},"output":{"colorSpace":"rec709","gamma":"linear"}},
    "graph":{"primarySource":"source","documentOutput":{"node":"a","port":"image"},"nodes":[
      {"id":"source","kind":"source"},
      {"id":"a","kind":"image-processor","backend":"native","identifier":"rawnode.native.exposure","enabled":true,"params":{"exposure":2},"inputs":{"image":{"node":"source","port":"image"}}},
      {"id":"b","kind":"image-processor","backend":"native","identifier":"rawnode.native.exposure","enabled":true,"params":{"exposure":-1},"inputs":{"image":{"node":"a","port":"image"}}}
    ]},"positions":{"a":{"x":-5,"y":-6},"b":{"x":7,"y":8}}}})");
  CHECK(!appendGrade(app, incoming, app.selectedNodeId()));
  CHECK(RenderRuntimeTestAccess::snapshot(app.renderer).epoch == epoch);
  CHECK(app.nodes.size() == 4 && app.documentOutput == image("end") && payload(app) == before);
  CHECK(app.selectedNodeId() == selection && app.paramFilter[0] == 'e' && app.inputEncoding == inputEncoding);
  CHECK(app.rawWorkingEncoding == rawDefault && app.defaultOutputEncoding == outputDefault);
  CHECK(!findNode(app, NodeId{"a"}) && !findNode(app, NodeId{"b"}));
  for (const auto &node : app.nodes) CHECK(node.processor.get() == processors.at(node.id.value));
  return true;
}

// Exercise the production UI action and its menu predicate without simulating
// ImGui key events. The shortcut calls this same action.
bool copyNodeEligibilityAndCapture() {
  Files files; Clipboard clipboard; App app;
  clipboard.runtime = &app.renderer;
  CHECK(applyGrade(app, grade(file(processor("b", "a", "-2") + ',' + source + ',' + processor("a", "camera", "1.5"), "b",
                                  R"(,"positions":{"a":{"x":1.25,"y":-8},"b":{"x":3,"y":4}})"))));
  app.path = files.path("photo.nef");
  write(inputSidecarPath(app.path), "untouched sidecar");
  CHECK(selectNode(app, NodeId{"a"}));
  app.paramFilter[0] = 'e';
  const auto before = payload(app), selection = app.selectedNodeId()->value;
  const auto *processorBefore = selectedNode(app)->processor.get();
  CHECK(canCopySelectedNode(app) && copySelectedNode(app));
  CHECK(app.getStatus() == "Copied node" && !clipboard.wroteUnderOwnership);
  PersistTransfer transfer; std::string error;
  CHECK(decodeTransferPayload(clipboard.text, transfer, error));
  const auto &node = std::get<PersistFragment>(transfer);
  CHECK(node.nodes.size() == 1 && node.nodes[0].id == "a" && node.nodes[0].paramsJson.at("exposure") == "1.5");
  CHECK(!node.nodes[0].inputs.at(ports::image) && node.positions.at("a").x == 1.25 && node.positions.at("a").y == -8);
  CHECK(payload(app) == before && app.selectedNodeId()->value == selection && app.paramFilter[0] == 'e');
  CHECK(selectedNode(app)->processor.get() == processorBefore && bytes(inputSidecarPath(app.path)) == "untouched sidecar");

  const auto copied = clipboard.text;
  Node unsupported(NodeOperation::TestImage); unsupported.id = NodeId{"unsupported"};
  CHECK(graph::addNode(app, std::move(unsupported)).ok());
  for (auto id : {std::optional<NodeId>{}, std::optional<NodeId>{app.primarySource},
                  std::optional<NodeId>{NodeId{"stale"}}, std::optional<NodeId>{NodeId{"unsupported"}}}) {
    app.selection = id ? InspectorSelection{*id} : InspectorSelection{}; // Include stale identities defensively.
    const auto epoch = RenderRuntimeTestAccess::snapshot(app.renderer).epoch;
    CHECK(!canCopySelectedNode(app) && !copySelectedNode(app) && clipboard.text == copied);
    CHECK(RenderRuntimeTestAccess::snapshot(app.renderer).epoch == epoch && app.selectedNodeId() == id);
  }
  CHECK(selectNode(app, NodeId{"a"}));
  app.sidecarWriteBlockedPath = app.path;
  const auto epoch = RenderRuntimeTestAccess::snapshot(app.renderer).epoch;
  CHECK(!canCopySelectedNode(app) && !copySelectedNode(app) && clipboard.text == copied);
  CHECK(RenderRuntimeTestAccess::snapshot(app.renderer).epoch == epoch);
  app.sidecarWriteBlockedPath.clear();

  PersistFragment captured; std::vector<std::string> warnings;
  CHECK(captureNodeFragment(app, {NodeId{"b"}, NodeId{"a"}}, captured, warnings));
  CHECK(captured.nodes[0].inputs.at(ports::image) == image("a") && !captured.nodes[1].inputs.at(ports::image));
  CHECK(captured.positions.size() == 2 && captured.nodes[0].paramsJson.at("exposure") == "-2");
  // Failure after capturing the first member must not publish a partial result
  // or warnings. Invalid opaque JSON exercises the shared serializer's refusal.
  findNode(app, NodeId{"a"})->preservedParamsJson["opaque"] = "invalid json";
  warnings = {"keep warnings"};
  CHECK(canCopySelectedNode(app) && !copySelectedNode(app) && clipboard.text == copied);
  CHECK(!captureNodeFragment(app, {NodeId{"b"}, NodeId{"a"}}, captured, warnings));
  CHECK(captured.nodes.size() == 2 && captured.nodes[1].paramsJson.count("opaque") == 0);
  CHECK(warnings == std::vector<std::string>{"keep warnings"});
  CHECK(RenderRuntimeTestAccess::snapshot(app.renderer).mutationDepth == 0);
  clearNodes(app);
  std::string json;
  CHECK(encodeTransferPayload(captured, json, error) && decodeTransferPayload(json, transfer, error));
  CHECK(std::get<PersistFragment>(transfer).positions.at("b").y == 4); // Detached after node destruction.

  for (const auto &backend : {"ofx", "ctl", "future"}) {
    const auto missing = grade(file(source + ',' + processor("opaque", "camera"), "opaque"));
    auto incoming = missing;
    auto &record = incoming.graph.nodes[1];
    record.backend = backend; record.identifier = "unavailable.processor";
    record.enabled = false; record.paramsJson = {{"big", "9007199254740993"}, {"opaque", R"({"curve":[0,0.12345678901234567890123456789]})"}};
    CHECK(applyGrade(app, incoming) && selectNode(app, NodeId{"opaque"}));
    CHECK(!selectedNode(app)->processor && canCopySelectedNode(app) && copySelectedNode(app));
    CHECK(decodeTransferPayload(clipboard.text, transfer, error));
    const auto &saved = std::get<PersistFragment>(transfer).nodes[0];
    CHECK(saved.backend == backend && saved.paramsJson == record.paramsJson && !saved.enabled && saved.id == "opaque");
  }
  return true;
}

bool fragmentsAndClipboard() {
  Clipboard clipboard; App app;
  CHECK(applyGrade(app, grade(file(processor("b", "a") + ',' + processor("branch", "a") + ',' + source + ',' + processor("a", "camera"), "b"))));
  app.nodePositions["a"] = {1,2}; app.nodePositions["b"] = {3,4};
  std::vector<std::string> warnings;
  PersistFragment fragment;
  CHECK(captureNodeFragment(app, {NodeId{"b"}, NodeId{"a"}}, fragment, warnings));
  CHECK(warnings.empty() && fragment.nodes.size() == 2 && fragment.nodes[1].inputs.at(ports::image) == std::nullopt);
  CHECK(fragment.nodes[0].inputs.at(ports::image) == image("a") && fragment.positions.size() == 2);
  std::string error;
  CHECK(encodeTransferPayload(fragment, clipboard.text, error));
  CHECK(selectNode(app, NodeId{"a"}) && pasteFromClipboard(app));
  const auto tail = *app.selectedNodeId();
  const auto entry = findNode(app, tail)->fixedInputs.at(ports::image)->nodeId;
  CHECK(tail != NodeId{"b"} && entry != NodeId{"a"} && findNode(app, entry)->fixedInputs.at(ports::image) == image("a"));
  CHECK(findNode(app, NodeId{"b"})->fixedInputs.at(ports::image) == (OutputRef{tail, ports::image}));
  CHECK(findNode(app, NodeId{"branch"})->fixedInputs.at(ports::image) == image("a"));
  CHECK(hasPosition(app, entry.value, 1,2) && hasPosition(app, tail.value, 3,4));
  // Capture may represent a branch, even though attachment deliberately cannot.
  CHECK(captureNodeFragment(app, {NodeId{"a"}, NodeId{"b"}, NodeId{"branch"}, entry, tail}, fragment, warnings));
  CHECK(encodeTransferPayload(fragment, clipboard.text, error));
  const auto before = payload(app), clipboardBefore = clipboard.text;
  CHECK(!pasteFromClipboard(app) && payload(app) == before && clipboard.text == clipboardBefore);
  for (const auto &invalid : {std::string(R"({"format":"rawnode-transfer","version":1,"kind":"node","graph":{"nodes":[]}})"),
                            std::string(R"({"format":"rawnode-transfer","version":2,"kind":"fragment","nodes":[{"id":"camera","kind":"source"}]})"),
                            std::string(R"({"format":"rawnode-transfer","version":2,"kind":"fragment","nodes":[],"nodes":[]})")}) {
    clipboard.text = invalid;
    CHECK(!pasteFromClipboard(app) && clipboard.text == invalid && payload(app) == before);
  }
  // Foreign IDs matching destination IDs cannot reconnect an omitted Image input.
  const std::string handFragment = R"({"format":"rawnode-transfer","version":2,"kind":"fragment","nodes":[{"id":"a","kind":"image-processor","backend":"future","identifier":"opaque","enabled":false,"params":{"big":9007199254740993},"inputs":{"image":null}}]})";
  clipboard.text = handFragment; selectNode(app, std::nullopt);
  const auto predecessor = app.documentOutput;
  CHECK(pasteFromClipboard(app));
  const auto *pasted = selectedNode(app);
  CHECK(pasted && pasted->id != NodeId{"a"} && pasted->fixedInputs.at(ports::image) == predecessor && !pasted->enabled);
  CHECK(!pasted->processor && pasted->preservedParamsJson.at("big") == "9007199254740993");
  return true;
}

bool fragmentSlotsAndExternalLinks() {
  const std::string mask = R"({"id":"mask","kind":"test-reference-mask","enabled":true,"inputs":{"reference":{"node":"camera","port":"image"}}})";
  const std::string effect = R"({"id":"effect","kind":"test-masked-image","enabled":false,"inputs":{"image":{"node":"camera","port":"image"},"mask":{"node":"mask","port":"mask"}}})";
  const std::string slots = R"({"id":"slots","kind":"test-slotted","enabled":true,"inputs":{"reference":{"node":"camera","port":"image"}},"slots":[{"id":"3","settings":{"enabled":false},"inputs":{"image":{"node":"effect","port":"image"},"mask":{"node":"mask","port":"mask"}}},{"id":"1","settings":{},"inputs":{"image":{"node":"camera","port":"image"}}}],"nextSlotId":"5"})";
  auto parsed = grade(file(source + ',' + mask + ',' + effect + ',' + slots, "slots",
                          R"(,"positions":{"slots":{"x":4,"y":-8}})"), true);
  auto restored = document_detail::restoreGraph(parsed.graph);
  App app; app.nodes.swap(restored.nodes); app.primarySource = restored.primarySource;
  app.documentOutput = restored.output; app.nodePositions = parsed.positions;
  std::vector<std::string> warnings;
  PersistFragment fragment;
  CHECK(captureNodeFragment(app, {NodeId{"effect"}, NodeId{"slots"}, NodeId{"mask"}}, fragment, warnings));
  CHECK(warnings.size() == 2); // Source Reference on mask and on slots, both reported.
  CHECK(!fragment.nodes[0].enabled && !fragment.nodes[0].inputs.at(ports::image));
  CHECK(fragment.nodes[0].inputs.at(ports::mask) == (OutputRef{NodeId{"mask"}, ports::mask}));
  CHECK(fragment.nodes[1].slots[0].id == SlotId{3} && !fragment.nodes[1].slots[0].settings.enabled);
  CHECK(fragment.nodes[1].slots[1].id == SlotId{1} && fragment.nodes[1].slots[1].settings.enabled);
  CHECK(fragment.nodes[1].nextSlotId == 5 && fragment.nodes[1].slots[0].inputs.at(ports::image) == image("effect"));
  CHECK(fragment.nodes[1].slots[0].inputs.at(ports::mask) == (OutputRef{NodeId{"mask"}, ports::mask}));
  CHECK(!fragment.nodes[1].slots[1].inputs.at(ports::image) && !fragment.nodes[2].inputs.at(ports::reference));
  std::string json, error; PersistTransfer decoded;
  CHECK(persist_detail::encodeTransferPayload(fragment, json, error, true));
  CHECK(persist_detail::decodeTransferPayload(json, decoded, error, true));
  CHECK(std::get<PersistFragment>(decoded).nodes[1].nextSlotId == 5 && json.find("groupOpen") == std::string::npos);
  CHECK(persist_detail::encodeTransferPayload(parsed, json, error, true));
  CHECK(persist_detail::decodeTransferPayload(json, decoded, error, true));
  const auto &gradeTransfer = std::get<PersistGrade>(decoded);
  CHECK(record(gradeTransfer, "slots").slots[0].id == SlotId{3});
  CHECK(record(gradeTransfer, "slots").nextSlotId == 5 && gradeTransfer.positions.at("slots").y == -8);
  App destination; document_detail::ActionTestOptions options; options.testOperations = true;
  CHECK(document_detail::applyGrade(destination, gradeTransfer, options));
  CHECK(findNode(destination, NodeId{"slots"})->nextSlotIdForPersistence() == 5);
  CHECK(findNode(destination, NodeId{"slots"})->slots[0].inputs.at(ports::mask) == (OutputRef{NodeId{"mask"}, ports::mask}));
  CHECK(!encodeTransferPayload(fragment, json, error)); // Test kinds never escape into production formats.
  CHECK(captureNodeFragment(app, {NodeId{"effect"}}, fragment, warnings));
  CHECK(warnings.size() == 1 && warnings[0].find("mask") != std::string::npos && !fragment.nodes[0].inputs.at(ports::mask));
  CHECK(captureNodeFragment(app, {NodeId{"mask"}}, fragment, warnings));
  CHECK(warnings == std::vector<std::string>{"Omitted external reference connection on mask"});
  CHECK(!fragment.nodes[0].inputs.at(ports::reference));
  const auto sizes = app.nodes.size();
  CHECK(!pasteFragment(app, fragment) && app.nodes.size() == sizes);
  return true;
}

bool pasteGradeToFilmstripSelection() {
  Files files;
  files.dir = fs::canonical(files.dir);
  Clipboard clipboard;
  const auto open = files.path("a-open.png");
  const auto hidden = files.path("b-hidden.png");
  const auto fresh = files.path("c-fresh.nef");
  const auto unselected = files.path("d-unselected.png");
  const Image pixels{{0.25f, 0.5f, 0.75f, 1.0f}, 1, 1};
  CHECK(writeImage(pixels, open) && writeImage(pixels, hidden));
  write(fresh, "not decodable as a photograph");
  write(unselected, "unselected photograph");
  const auto previousGrade = file(source + ',' + processor("old", "camera", "-1"), "old");
  const std::string rejected = R"({"format":"rawnode","version":1,"metadata": { "mark" : "reject" }})";
  write(inputSidecarPath(open), previousGrade);
  write(inputSidecarPath(hidden), rejected);
  write(inputSidecarPath(unselected), previousGrade);

  const std::string radial = R"({"id":"radial","kind":"native-radial-mask","backend":"native","identifier":"rawnode.native.radial-mask","enabled":true,"params":{"radiusX":0.25},"inputs":{"reference":{"node":"camera","port":"image"}}})";
  const std::string masked = R"({"id":"masked","kind":"image-processor","backend":"native","identifier":"rawnode.native.exposure","enabled":true,"strength":0.375,"params":{"exposure":2.5},"inputs":{"image":{"node":"camera","port":"image"},"mask":{"node":"radial","port":"mask"}}})";
  const std::string unavailable = R"({"id":"branch","kind":"image-processor","backend":"future","identifier":"missing.branch","enabled":false,"params":{"kept":42},"inputs":{"image":{"node":"camera","port":"image"}}})";
  App sourceApp;
  CHECK(applyGrade(sourceApp, grade(file(source + ',' + radial + ',' + masked + ',' + unavailable, "masked",
                                       R"(,"positions":{"masked":{"x":13,"y":-17}})"))));
  CHECK(copyGrade(sourceApp));

  App app;
  CHECK(openFolder(app, files.dir.u8string()));
  // The editor path may spell the same sidecar differently from Filmstrip.
  const auto openSpelling = files.path("./a-open.png");
  CHECK(openPath(app, openSpelling) && app.path == openSpelling);
  app.filmstripSelection = {fresh, hidden, open};
  app.filmstripAnchor = hidden;
  app.filmstripMarkFilter = PhotoMark::Pick;
  const auto selected = app.filmstripSelection;
  const auto snapshot = captureFilmstripSelection(app);
  CHECK(snapshot.paths == (std::vector<std::string>{open, hidden, fresh}) && snapshot.hidden == 2);
  const auto before = payload(app);
  const auto openBytes = bytes(inputSidecarPath(open));
  const auto historySize = app.history.size();
  const auto preview = app.preview;
  const auto demand = app.renderer.previewDemand();
  app.parameterGesture = ui::ParameterGesture{0, app.path, NodeId{"old"}, "exposure", 1.25};
  std::string confirmation;
  int reports = 0;
  const auto report = [&](const std::string &) { ++reports; };
  CHECK(!pasteFullGradeToSelected(app, [&](const std::string &message) {
    confirmation = message;
    return false;
  }, report));
  CHECK(confirmation.find("3 selected, 2 hidden") != std::string::npos &&
        confirmation.find("will be replaced") != std::string::npos && confirmation.find("Undo") != std::string::npos);
  CHECK(reports == 0 && app.parameterGesture && app.history.size() == historySize &&
        app.renderer.previewDemand() == demand);
  CHECK(payload(app) == before);
  CHECK(bytes(inputSidecarPath(open)) == openBytes && bytes(inputSidecarPath(hidden)) == rejected &&
        !fs::exists(inputSidecarPath(fresh)));
  CHECK(pasteFullGradeToSelected(app, [](const auto &) { return true; }, report));
  CHECK(reports == 0 && app.getStatus() == "3 saved, 0 failed." && !app.parameterGesture);
  CHECK(app.path == openSpelling && app.filmstripSelection == selected && app.filmstripAnchor == hidden &&
        app.filmstripMarkFilter == PhotoMark::Pick && app.currentPhotoMark == PhotoMark::Pick);
  CHECK(app.preview == preview && app.renderer.previewDemand() > demand && app.history.size() == historySize + 2);
  CHECK(app.documentOutput == image("masked") && hasPosition(app, "masked", 13, -17));
  CHECK(findNode(app, NodeId{"masked"})->strength == 0.375 && findNode(app, NodeId{"branch"})->isMissingProcessor());

  std::string error;
  for (const auto &path : snapshot.paths) {
    PersistFile saved;
    CHECK(readGraphSidecar(inputSidecarPath(path), saved, error) == SidecarReadStatus::Loaded && saved.grade);
    CHECK(saved.metadataJson == (path == fresh ? std::nullopt : std::optional<std::string>(
        path == open ? R"({ "mark" : "pick" })" : R"({ "mark" : "reject" })")));
    const auto &stored = *saved.grade;
    CHECK(stored.graph.nodes.size() == 4 && stored.graph.documentOutput == image("masked"));
    CHECK(record(stored, "masked").inputs.at(ports::mask) == (OutputRef{NodeId{"radial"}, ports::mask}));
    CHECK(record(stored, "radial").inputs.at(ports::reference) == image("camera"));
    CHECK(record(stored, "masked").enabled && record(stored, "masked").strength == 0.375 &&
          record(stored, "masked").paramsJson.at("exposure") == "2.5");
    CHECK(!record(stored, "branch").enabled && record(stored, "branch").identifier == "missing.branch" &&
          record(stored, "branch").paramsJson.at("kept") == "42" &&
          record(stored, "branch").inputs.at(ports::image) == image("camera"));
    CHECK(stored.positions.at("masked").y == -17 && stored.color.rawColorSpace == "rec2020" &&
          stored.color.rawGamma == "linear" && stored.color.outputColorSpace == "display-p3" &&
          stored.color.outputGamma == "srgb");
  }
  const auto hiddenGrade = bytes(inputSidecarPath(hidden)), freshGrade = bytes(inputSidecarPath(fresh));
  CHECK(bytes(inputSidecarPath(unselected)) == previousGrade);
  CHECK(app.history.undo(app) && app.documentOutput == image("old") &&
        std::get<double>(findNode(app, NodeId{"old"})->processor->parameters().front().value) == 1.25);
  CHECK(bytes(inputSidecarPath(hidden)) == hiddenGrade && bytes(inputSidecarPath(fresh)) == freshGrade);
  CHECK(app.history.redo(app) && app.documentOutput == image("masked"));
  CHECK(openPath(app, hidden) && app.documentOutput == image("masked") && app.currentPhotoMark == PhotoMark::Reject);
  CHECK(openPath(app, open) && app.documentOutput == image("masked") && !app.history.canUndo());
  return true;
}

bool applyPresetWithPartialSuccess() {
  Files files;
  files.dir = fs::canonical(files.dir);
  Clipboard clipboard;
  const auto open = files.path("a-open.png");
  const auto malformed = files.path("b-malformed.nef");
  const auto unsupported = files.path("c-unsupported.nef");
  const auto legacy = files.path("d-legacy.nef");
  const auto removed = files.path("e-removed.nef");
  const auto blocked = files.path("f-blocked.nef");
  const auto valid = files.path("g-valid.nef");
  const auto preset = files.path("source-only.rawnode.json");
  const auto old = file(source + ',' + processor("old", "camera"), "old");
  const std::string unsupportedBytes = R"({"format":"rawnode","version":99})";
  CHECK(writeImage(Image{{0.25f, 0.5f, 0.75f, 1.0f}, 1, 1}, open));
  for (const auto &path : {malformed, unsupported, legacy, removed, blocked, valid}) write(path, "invalid RAW");
  write(inputSidecarPath(open), old);
  write(inputSidecarPath(malformed), "malformed sidecar");
  write(inputSidecarPath(unsupported), unsupportedBytes);
  write(legacyInputSidecarPath(legacy), "legacy sidecar");
  CHECK(fs::create_directory(fs::u8path(inputSidecarPath(blocked))));
  write(inputSidecarPath(valid), old);
  write(preset, file(source));

  App app;
  CHECK(openFolder(app, files.dir.u8string()) && app.path == open);
  app.filmstripSelection = {valid, blocked, removed, legacy, unsupported, malformed};
  app.filmstripAnchor = legacy;
  const auto preview = app.preview;
  const auto historySize = app.history.size();
  std::string details;
  const auto report = [&](const std::string &message) { details = message; };
  int confirmations = 0;
  const auto confirm = [&](const std::string &) { ++confirmations; return true; };
  CHECK(selectNode(app, NodeId{"old"}) && copySelectedNode(app));
  CHECK(!pasteFullGradeToSelected(app, confirm, report) && confirmations == 0);
  CHECK(!applyPresetToSelected(app, inputSidecarPath(unsupported), confirm, report) &&
        confirmations == 0 && details.empty());
  CHECK(copyGrade(app));
  {
    auto exportLease = app.renderer.acquireExport();
    CHECK(app.renderer.exportInProgress() && !canApplyGradeToSelected(app));
    CHECK(!pasteFullGradeToSelected(app, confirm, report) && !applyPresetToSelected(app, preset, confirm, report));
    CHECK(confirmations == 0 && details.empty());
    CHECK(bytes(inputSidecarPath(valid)) == old);
  }
  const auto demand = app.renderer.previewDemand();
  size_t mutations = 0;
  RenderRuntimeTestAccess::observe(app.renderer, &mutations, [](void *context, auto event) noexcept {
    if (event == RenderRuntimeTestAccess::Event::MutationCompleted) ++*static_cast<size_t *>(context);
  });
  const bool allSaved = applyPresetToSelected(app, preset, [&](const std::string &) {
    ++confirmations;
    // The already loaded preset and captured paths survive changes during
    // confirmation. A vanished photograph still gets a failure.
    app.filmstripSelection = {open};
    return fs::remove(fs::u8path(preset)) && fs::remove(fs::u8path(removed));
  }, report);
  RenderRuntimeTestAccess::observe(app.renderer, nullptr, nullptr);
  CHECK(!allSaved && confirmations == 1 && details.find("1 saved, 5 failed.\n") == 0 &&
        details.find("\n\n") == std::string::npos);
  CHECK(details.find(malformed + ": " + inputSidecarPath(malformed)) == std::string::npos);
  size_t nextFailure = 0;
  for (const auto &path : {malformed, unsupported, legacy, removed, blocked}) {
    const auto found = details.find(path, nextFailure);
    CHECK(found != std::string::npos);
    nextFailure = found + path.size();
  }
  CHECK(app.path == open && app.preview == preview && app.renderer.previewDemand() == demand && mutations == 0 &&
        app.documentOutput == image("old") && app.history.size() == historySize && app.selectedNodeId() == NodeId{"old"});
  CHECK(app.filmstripSelection == (std::unordered_set<std::string>{open}) &&
        app.filmstripAnchor == legacy && bytes(inputSidecarPath(open)) == old);
  CHECK(bytes(inputSidecarPath(malformed)) == "malformed sidecar" &&
        bytes(inputSidecarPath(unsupported)) == unsupportedBytes && bytes(legacyInputSidecarPath(legacy)) == "legacy sidecar");
  CHECK(!fs::exists(inputSidecarPath(legacy)) && !fs::exists(inputSidecarPath(removed)) &&
        fs::is_directory(inputSidecarPath(blocked)));
  PersistFile saved;
  std::string error;
  CHECK(readGraphSidecar(inputSidecarPath(valid), saved, error) == SidecarReadStatus::Loaded &&
        saved.grade && saved.grade->graph.nodes.size() == 1 && saved.grade->graph.documentOutput == image("camera"));
  CHECK(saved.metadataJson == R"({ "mark" : "pick" })");
  return true;
}

bool protectedOpenGradeInSelection() {
  Files files;
  files.dir = fs::canonical(files.dir);
  Clipboard clipboard;
  const auto open = files.path("a-open.png");
  const auto unopened = files.path("b-unopened.nef");
  const auto sidecar = inputSidecarPath(open);
  CHECK(writeImage(Image{{0.25f, 0.5f, 0.75f, 1.0f}, 1, 1}, open));
  write(unopened, "invalid RAW");
  write(sidecar, "malformed grade");
  App app;
  CHECK(openFolder(app, files.dir.u8string()) && app.path == open && app.isPhotoProtected());
  const auto warning = app.persistenceWarning;
  const auto preview = app.preview;
  const auto output = app.documentOutput;
  const auto demand = app.renderer.previewDemand();
  // Repair on disk leaves the live document protected until reopening.
  const auto repaired = file(source + ',' + processor("repaired", "camera"), "repaired");
  write(sidecar, repaired);
  app.filmstripSelection = {open, unopened};
  std::string error, details;
  CHECK(encodeTransferPayload(grade(file(source)), clipboard.text, error));
  CHECK(!pasteFullGradeToSelected(app, [](const auto &) { return true; },
                                 [&](const auto &message) { details = message; }));
  CHECK(details.find("1 saved, 1 failed.\n" + open + ": This photograph is read-only.") == 0);
  CHECK(bytes(sidecar) == repaired && app.persistenceWarning == warning && app.isPhotoProtected());
  CHECK(app.path == open && app.preview == preview && app.documentOutput == output &&
        app.renderer.previewDemand() == demand && app.history.size() == 0);
  PersistFile saved;
  CHECK(readGraphSidecar(inputSidecarPath(unopened), saved, error) == SidecarReadStatus::Loaded &&
        saved.grade && saved.grade->graph.documentOutput == image("camera"));
  return true;
}

bool openGradeHistoryWarning() {
  Files files;
  files.dir = fs::canonical(files.dir);
  Clipboard clipboard;
  const auto open = files.path("a-open.png");
  const auto unopened = files.path("b-unopened.nef");
  CHECK(writeImage(Image{{0.25f, 0.5f, 0.75f, 1.0f}, 1, 1}, open));
  write(unopened, "invalid RAW");
  App app;
  CHECK(openFolder(app, files.dir.u8string()) && app.path == open);
  app.history = GradeHistory{GradeHistory::defaultUndoSteps, 2000};
  CHECK(app.history.reset(app) && app.history.size() == 1);
  app.filmstripSelection = {open, unopened};

  // A valid opaque parameter exceeds the history cap but can be persisted.
  auto incoming = grade(file(source + ',' + processor("replacement", "camera"), "replacement"));
  const auto opaque = jsonStringValue(std::string(4096, 'x'));
  incoming.graph.nodes.back().paramsJson["large"] = opaque;
  std::string error, details;
  CHECK(encodeTransferPayload(incoming, clipboard.text, error));
  CHECK(pasteFullGradeToSelected(app, [](const auto &) { return true; },
                                [&](const auto &message) { details = message; }));
  CHECK(app.getStatus() == "2 saved, 0 failed." &&
        details.find("2 saved, 0 failed.\n" + open + ": Undo history could not be recorded") == 0);
  CHECK(app.history.hasUnrecordedEdit() && !app.history.canUndo() && !app.history.canRedo() &&
        app.history.size() == 1 && app.history.cursor() == 0);
  CHECK(app.persistenceWarning.empty() && app.documentOutput == image("replacement"));
  for (const auto &path : {open, unopened}) {
    PersistFile saved;
    CHECK(readGraphSidecar(inputSidecarPath(path), saved, error) == SidecarReadStatus::Loaded &&
          saved.grade && saved.grade->graph.documentOutput == image("replacement") &&
          record(*saved.grade, "replacement").paramsJson.at("large") == opaque);
  }
  return true;
}

bool openGradeSaveFailure() {
  Files files;
  files.dir = fs::canonical(files.dir);
  Clipboard clipboard;
  const auto open = files.path("a-open.png");
  const auto unopened = files.path("b-unopened.nef");
  const auto sidecar = fs::u8path(inputSidecarPath(open));
  CHECK(writeImage(Image{{0.25f, 0.5f, 0.75f, 1.0f}, 1, 1}, open));
  write(unopened, "invalid RAW");
  const auto old = file(source + ',' + processor("old", "camera"), "old");
  write(sidecar.u8string(), old);
  std::string error;
  CHECK(encodeTransferPayload(grade(file(source)), clipboard.text, error));
  App app;
  CHECK(openFolder(app, files.dir.u8string()) && app.path == open);
  app.filmstripSelection = {open, unopened};
  // A directory appearing at the live sidecar path causes a real save failure
  // even for privileged test runners. Restore the original for the retry.
  const auto backup = files.dir / "original-sidecar.bak";
  fs::rename(sidecar, backup);
  CHECK(fs::create_directory(sidecar));
  std::string details;
  const bool allSaved = pasteFullGradeToSelected(app, [](const auto &) { return true; },
                                               [&](const auto &message) { details = message; });
  CHECK(!allSaved && details.find("1 saved, 1 failed.\nGrade changed in the editor but could not be saved. " +
                                  sidecar.u8string() + ": Destination is not a regular file") == 0);
  CHECK(fs::is_directory(sidecar) && bytes(backup.u8string()) == old);
  CHECK(fs::remove(sidecar));
  fs::rename(backup, sidecar);
  CHECK(bytes(sidecar.u8string()) == old && !app.persistenceWarning.empty());
  CHECK(app.documentOutput == image("camera") && app.history.undo(app) && app.documentOutput == image("old"));
  CHECK(app.history.redo(app) && saveCurrentInputSidecar(app) && app.persistenceWarning.empty());
  CHECK(openPath(app, open) && app.documentOutput == image("camera"));
  return true;
}
} // namespace

bool testPresetsAndClipboard() {
  CHECK(strengthClipboard());
  for (const auto &test : {
      std::make_pair("over-depth preset/direct grade/clipboard refusal preserves complete document and demand", excessiveDepthTransfers),
      std::make_pair("production Copy Node eligibility, detached capture, opaque data and failure atomicity", copyNodeEligibilityAndCapture),
      std::make_pair("complete Source-only/branched presets, metadata, overwrite and atomic failures", completePresetsAndOverwrite),
      std::make_pair("Replace preserves pixels, metadata/defaults, replaces positions and enforces protection", replaceAndProtection),
      std::make_pair("linear middle/end Append preserves branches, bindings/positions and rejects atomically", linearAppendAndRejection),
      std::make_pair("selected final-node Append/Paste updates Output and evaluates the complete chain", insertAfterSelectedFinalNode),
      std::make_pair("Source/Output selection appends paste and preset through UI actions", endpointSelectionAppendsThroughActions),
      std::make_pair("Preset Panel hierarchy, filtering, visibility, refresh and root changes", presetPanelDiscoveryAndRefresh),
      std::make_pair("discovered preset uses existing Replace, Append and missing-file diagnostics", discoveredPresetThroughActions),
      std::make_pair("incoming off-spine consumer rejects without changing document state", rejectIncomingOffSpineConsumer),
      std::make_pair("independent fragment capture, fresh IDs, detached links and real clipboard refusal", fragmentsAndClipboard),
      std::make_pair("internal Mask/Reference/Slot state and external-link diagnostics", fragmentSlotsAndExternalLinks),
      std::make_pair("selected full grade preserves hidden selection, metadata, topology and live Undo", pasteGradeToFilmstripSelection),
      std::make_pair("selected Source-only preset skips decoding and continues past protected or missing targets", applyPresetWithPartialSuccess),
      std::make_pair("selected protected open photo stays read-only while other grades are saved", protectedOpenGradeInSelection),
      std::make_pair("failed Undo recording warns while the live and unopened grades still save", openGradeHistoryWarning),
      std::make_pair("open selected grade remains undoable when its sidecar save fails", openGradeSaveFailure)}) {
    if (!test.second()) { std::fprintf(stderr, "preset/clipboard group failed: %s\n", test.first); return false; }
    std::printf("ok  Step 7 presets/clipboard: %s\n", test.first);
  }
  return true;
}
