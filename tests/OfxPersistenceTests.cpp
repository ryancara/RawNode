#include "OfxPersistenceTests.h"

#include "GraphEvaluator.h"
#include "DocumentMutation.h"
#include "NodeGraph.h"
#include "RenderRuntimeTestAccess.h"
#include "ofx/OfxHost.h"
#include "ofx/OfxHostPriv.h"
#include "persist/DocumentActionsPriv.h"
#include "processors/OfxProcessor.h"
#include "ui/UiContext.h"

#include "imgui.h"
#include "imgui_internal.h"
#include "ofxParam.h"
#include "ofxProperty.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) { \
  std::fprintf(stderr, "OFX persistence check failed at line %d: %s\n", __LINE__, #expression); return false; \
} } while (false)

namespace {
namespace fs = std::filesystem;
struct Files {
  fs::path dir = fs::temp_directory_path() / ("rawnode-ofx-persistence-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Files() { fs::create_directory(dir); }
  ~Files() { std::error_code ignored; fs::remove_all(dir, ignored); }
  std::string path(const char *name) const { return (dir / name).string(); }
};

template <class Suite>
const Suite &suite(const char *name) {
  return *static_cast<const Suite *>(gOfxHost.fetchSuite(gOfxHost.host, name, 1));
}
const auto &properties() { return suite<OfxPropertySuiteV1>(kOfxPropertySuite); }
const auto &effects() { return suite<OfxImageEffectSuiteV1>(kOfxImageEffectSuite); }
const auto &parameters() { return suite<OfxParameterSuiteV1>(kOfxParameterSuite); }

OfxParamHandle paramHandle(OfxParamSetHandle params, const char *name) {
  OfxParamHandle param = nullptr;
  parameters().paramGetHandle(params, name, &param, nullptr);
  return param;
}

// The plugin reads through the real OFX suites during CreateInstance and renders
// from private cached state. Merely restoring the visible values cannot pass.
struct Plugin {
  struct Cache {
    double visibleAtCreate = 0, hiddenAtCreate = 0, gain = 0;
    int notifications = 0, syncs = 0;
  };
  OfxPlugin plugin{};
  int index = int(gPlugins.size());
  int creates = 0, destroys = 0, live = 0, invalidDestroys = 0, preCreationNotifications = 0;
  const std::thread::id controlThread = std::this_thread::get_id();
  bool lifecycleOnControlThread = true;
  OfxStatus createStatus = kOfxStatOK;
  bool adjustGainOnCreate = false;
  bool syncCacheOnCapture = false, pushChangesPersistent = false;
  std::function<void(OfxParamSetHandle)> inspectInitialValues;
  Plugin() {
    plugin.pluginIdentifier = "org.rawnode.selftest.persistence";
    plugin.mainEntry = [](const char *action, const void *handle, OfxPropertySetHandle inArgs, OfxPropertySetHandle) {
      const auto effectHandle = static_cast<OfxImageEffectHandle>(const_cast<void *>(handle));
      OfxPropertySetHandle props = nullptr;
      effects().getPropertySet(effectHandle, &props);
      void *probe = nullptr, *data = nullptr;
      properties().propGetPointer(props, "selftest-probe", 0, &probe);
      properties().propGetPointer(props, kOfxPropInstanceData, 0, &data);
      auto &self = *static_cast<Plugin *>(probe);
      auto *cache = static_cast<Cache *>(data);
      OfxParamSetHandle params = nullptr;
      effects().getParamSet(effectHandle, &params);
      const auto readGain = [&] {
        double visible = 0, hidden = 0;
        parameters().paramGetValue(paramHandle(params, "visiblePersistent"), &visible);
        parameters().paramGetValue(paramHandle(params, "hiddenPersistent"), &hidden);
        return visible * hidden;
      };
      if (!std::strcmp(action, kOfxActionCreateInstance)) {
        ++self.creates;
        self.lifecycleOnControlThread &= std::this_thread::get_id() == self.controlThread;
        if (self.inspectInitialValues) self.inspectInitialValues(params);
        if (self.createStatus != kOfxStatOK && self.createStatus != kOfxStatReplyDefault) return self.createStatus;
        auto state = std::make_unique<Cache>();
        parameters().paramGetValue(paramHandle(params, "visiblePersistent"), &state->visibleAtCreate);
        parameters().paramGetValue(paramHandle(params, "hiddenPersistent"), &state->hiddenAtCreate);
        state->gain = readGain();
        properties().propSetPointer(props, kOfxPropInstanceData, 0, state.release());
        ++self.live;
        // An intentional plugin edit detects accidental second restoration.
        if (self.adjustGainOnCreate) parameters().paramSetValue(paramHandle(params, "visiblePersistent"), 6.0);
        return self.createStatus;
      }
      if (!std::strcmp(action, kOfxActionDestroyInstance)) {
        ++self.destroys;
        self.lifecycleOnControlThread &= std::this_thread::get_id() == self.controlThread;
        if (!cache) { ++self.invalidDestroys; return kOfxStatFailed; }
        delete cache;
        --self.live;
        properties().propSetPointer(props, kOfxPropInstanceData, 0, nullptr);
        return kOfxStatOK;
      }
      if (!std::strcmp(action, kOfxActionBeginInstanceChanged) ||
          !std::strcmp(action, kOfxActionInstanceChanged) ||
          !std::strcmp(action, kOfxActionEndInstanceChanged)) {
        if (!cache) { ++self.preCreationNotifications; return kOfxStatFailed; }
        ++cache->notifications;
        if (self.pushChangesPersistent && !std::strcmp(action, kOfxActionInstanceChanged)) {
          char *name = nullptr;
          properties().propGetString(inArgs, kOfxPropName, 0, &name);
          if (name && !std::strcmp(name, "trigger")) {
            double gain = 0; parameters().paramGetValue(paramHandle(params, "visiblePersistent"), &gain);
            parameters().paramSetValue(paramHandle(params, "visiblePersistent"), gain + 1);
          }
        }
        cache->gain = readGain(); // Ordinary UI edits still update private state.
        return kOfxStatOK;
      }
      if (!std::strcmp(action, kOfxActionSyncPrivateData) && self.syncCacheOnCapture) {
        if (!cache) return kOfxStatFailed;
        ++cache->syncs;
        // The combined fixture keeps hidden gain at its default 1. This writes
        // the actual render cache back, including a stale cache under mutation.
        return parameters().paramSetValue(paramHandle(params, "visiblePersistent"), cache->gain);
      }
      if (std::strcmp(action, kOfxImageEffectActionRender)) return kOfxStatReplyDefault;
      if (!cache) return kOfxStatFailed;
      auto *effect = static_cast<Effect *>(const_cast<void *>(handle));
      for (int i = 0; i < effect->w * effect->h * 4; ++i)
        effect->dst[i] = effect->src[i] * (i % 4 == 3 ? 1.0f : float(cache->gain));
      return kOfxStatOK;
    };
    PluginEntry entry{};
    entry.plugin = &plugin;
    entry.label = "Persistence fixture";
    entry.descriptor = std::make_unique<Effect>();
    propSetPointer(H(&entry.descriptor->props), "selftest-probe", 0, this);
    for (bool hidden : {false, true}) for (bool persistent : {false, true}) {
      const std::string id = std::string(hidden ? "hidden" : "visible") + (persistent ? "Persistent" : "Transient");
      auto param = std::make_unique<Param>();
      param->name = id;
      param->type = kOfxParamTypeDouble;
      propSetString(H(&param->props), kOfxPropLabel, 0, id.c_str());
      propSetInt(H(&param->props), kOfxParamPropSecret, 0, hidden);
      propSetInt(H(&param->props), kOfxParamPropPersistant, 0, persistent);
      propSetDouble(H(&param->props), kOfxParamPropDefault, 0, 1.0);
      entry.descriptor->params.push_back(std::move(param));
    }
    // A hidden custom value also exercises the private-data string representation
    // and omitted Persistant property (the OFX default is true).
    auto custom = std::make_unique<Param>();
    custom->name = "privateText";
    custom->type = kOfxParamTypeCustom;
    propSetInt(H(&custom->props), kOfxParamPropSecret, 0, 1);
    entry.descriptor->params.push_back(std::move(custom));
    gPlugins.push_back(std::move(entry));
  }
  ~Plugin() { gPlugins.pop_back(); } // Apps/instances must die before the descriptor.
};

// Use the application's real clipboard callbacks and real Inspector drawing,
// without a window system or GL context.
struct Ui {
  ImGuiContext *previous = ImGui::GetCurrentContext();
  ImGuiContext *context = ImGui::CreateContext();
  std::string clipboard, activeFilter;
  ImRect item;
  ImVec2 reset;
  Ui() {
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr; io.ConfigInputTrickleEventQueue = false;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    unsigned char *pixels; int width, height;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    auto &platform = ImGui::GetPlatformIO();
    platform.Platform_ClipboardUserData = this;
    platform.Platform_GetClipboardTextFn = [](ImGuiContext *) {
      return static_cast<Ui *>(ImGui::GetPlatformIO().Platform_ClipboardUserData)->clipboard.c_str();
    };
    platform.Platform_SetClipboardTextFn = [](ImGuiContext *, const char *text) {
      static_cast<Ui *>(ImGui::GetPlatformIO().Platform_ClipboardUserData)->clipboard = text;
    };
  }
  ~Ui() { ImGui::DestroyContext(context); ImGui::SetCurrentContext(previous); }
  std::string inspector(App &app, const char *filter) {
    activeFilter = filter;
    std::snprintf(app.paramFilter, sizeof app.paramFilter, "%s", filter);
    auto &io = ImGui::GetIO(); io.DisplaySize = {800, 800}; io.DeltaTime = 1.0f / 60;
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({600, 700});
    ImGui::Begin("OFX persistence Inspector");
    ImGui::LogToBuffer(0);
    drawInspector(app);
    item = context->LastItemData.Rect;
    reset = {ImGui::GetWindowPos().x + ImGui::GetStyle().WindowPadding.x + ImGui::GetFrameHeight() / 2, item.GetCenter().y};
    const std::string text = context->LogBuffer.c_str();
    ImGui::LogFinish();
    ImGui::End();
    ImGui::EndFrame();
    return text;
  }
  void tick(App &app) { const auto filter = activeFilter; inspector(app, filter.c_str()); }
  void click(App &app, ImVec2 point) {
    ImGui::GetIO().AddMousePosEvent(point.x, point.y); tick(app);
    ImGui::GetIO().AddMouseButtonEvent(0, true); tick(app);
    ImGui::GetIO().AddMouseButtonEvent(0, false); tick(app);
  }
  void key(App &app, ImGuiKey key, bool modifier = false) {
    auto &io = ImGui::GetIO(); const auto mod = io.ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl;
    if (modifier) io.AddKeyEvent(mod, true);
    io.AddKeyEvent(key, true); tick(app); io.AddKeyEvent(key, false);
    if (modifier) io.AddKeyEvent(mod, false);
    tick(app);
  }
  void type(App &app, const char *value) {
    key(app, ImGuiKey_A, true); ImGui::GetIO().AddInputCharactersUTF8(value); tick(app);
  }

};

const std::string privateText = "analysis \"state\"\n\u03bb";
const std::string unknownJson = R"({"integer":9007199254740993,"curve":[0,0.12345678901234567890123456789]})";
ProcessorParameter parameter(const Node &node, const char *id) {
  for (const auto &param : node.processor->parameters()) if (param.id == id) return param;
  throw std::runtime_error(std::string("Missing fixture parameter: ") + id);
}
const Plugin::Cache &cache(const Node &node) {
  const auto *ofx = static_cast<const OfxProcessor *>(node.processor.get());
  return *static_cast<Plugin::Cache *>(ofx->effect()->props.m.at(kOfxPropInstanceData)[0].p);
}
const PersistNode &record(const PersistGraph &graph, const NodeId &id) {
  for (const auto &node : graph.nodes) if (node.id == id.value) return node;
  throw std::runtime_error("Missing fixture node");
}
bool savedValues(const PersistGraph &graph, const NodeId &id) {
  const auto &params = record(graph, id).paramsJson;
  CHECK(params.size() == 4 && params.at("visiblePersistent") == "2" && params.at("hiddenPersistent") == "3");
  CHECK(params.count("privateText") && params.at("future") == unknownJson);
  CHECK(!params.count("visibleTransient") && !params.count("hiddenTransient"));
  return true;
}
bool restoredValues(const Node &node) {
  CHECK(node.processor && node.processor->backend() == ProcessorBackend::OFX);
  CHECK(parameter(node, "visiblePersistent").value == ParameterValue(2.0));
  CHECK(parameter(node, "hiddenPersistent").value == ParameterValue(3.0));
  CHECK(parameter(node, "visibleTransient").value == ParameterValue(1.0));
  CHECK(parameter(node, "hiddenTransient").value == ParameterValue(1.0));
  CHECK(parameter(node, "privateText").value == ParameterValue(privateText));
  CHECK(cache(node).visibleAtCreate == 2.0 && cache(node).hiddenAtCreate == 3.0);
  CHECK(cache(node).gain == 6.0 && cache(node).notifications == 0);
  CHECK(node.preservedParamsJson.at("future") == unknownJson);
  for (bool hidden : {false, true}) for (bool persistent : {false, true}) {
    const auto id = std::string(hidden ? "hidden" : "visible") + (persistent ? "Persistent" : "Transient");
    const auto param = parameter(node, id.c_str());
    CHECK(param.secret == hidden && param.persistValue == persistent);
  }
  CHECK(parameter(node, "privateText").secret && parameter(node, "privateText").persistValue);
  return true;
}
bool pixels(const App &app, float gain = 6.0f) {
  // Independently specified RGB gain, alpha unchanged. Negative and HDR
  // samples deliberately distinguish persistence correctness from clipping.
  auto input = std::make_shared<Image>();
  input->w = input->h = 1; input->px = {0.25f, -0.5f, 2.0f, 0.375f};
  const auto result = evaluateGraph({app.nodes, app.primarySource, app.documentOutput}, app.documentOutput,
                                   {EvaluationPurpose::Preview, 1, 1, 1, 1}, input);
  CHECK(result.state == EvaluationState::Available && result.diagnostics.empty());
  const auto *image = std::get_if<ImageValue>(&result.value);
  CHECK(image && *image && (*image)->w == 1 && (*image)->h == 1);
  CHECK((*image)->px == (std::vector<float>{0.25f * gain, -0.5f * gain, 2.0f * gain, 0.375f}));
  // Also process the document's actual decoded photograph after application or
  // reopen. Its independently expected operation is the same RGB gain.
  auto photo = std::make_shared<Image>(app.full);
  CHECK(photo->w == 1 && photo->h == 1 && photo->px.size() == 4);
  const auto processed = evaluateGraph({app.nodes, app.primarySource, app.documentOutput}, app.documentOutput,
                                      {EvaluationPurpose::Preview, 1, 1, 1, 1}, photo);
  CHECK(processed.state == EvaluationState::Available && processed.diagnostics.empty());
  const auto *actual = std::get_if<ImageValue>(&processed.value);
  CHECK(actual && *actual && (*actual)->px.size() == 4);
  for (size_t i = 0; i < 4; ++i)
    CHECK((*actual)->px[i] == photo->px[i] * (i == 3 ? 1.0f : gain));
  return true;
}

bool productionRoundTrips(Plugin &plugin) {
  Files files; Ui ui;
  const auto photo = files.path("photo.png"), preset = files.path("preset.rawnode.json");
  Image input; input.w = input.h = 1; input.px = {0.25f, 0.5f, 0.75f, 1.0f};
  CHECK(writeImage(input, photo, {RgbGamut::Rec709, TransferFunction::Linear}));
  const auto openDestination = [&](App &destination, const char *name) {
    const auto path = files.path(name);
    return writeImage(input, path, {RgbGamut::Rec709, TransferFunction::Linear}) && openPath(destination, path);
  };
  App app;
  CHECK(openPath(app, photo) && addNode(app, plugin.index));
  const auto id = *app.selectedNodeId();
  auto &node = *findNode(app, id);
  CHECK(setNodeParameterValue(app, id, "visiblePersistent", 2.0));
  CHECK(setNodeParameterValue(app, id, "hiddenPersistent", 3.0));
  CHECK(setNodeParameterValue(app, id, "visibleTransient", 17.0));
  CHECK(setNodeParameterValue(app, id, "hiddenTransient", 19.0));
  CHECK(node.processor->setParameterValue("privateText", privateText));
  node.preservedParamsJson["future"] = unknownJson;
  // Now-known transient data must be erased, while unknown data survives.
  node.preservedParamsJson["visibleTransient"] = "23";
  node.preservedParamsJson["hiddenTransient"] = "29";
  CHECK(pixels(app));

  CHECK(saveCurrentInputSidecar(app));
  PersistFile saved; std::string error;
  CHECK(readGraphSidecar(inputSidecarPath(photo), saved, error) == SidecarReadStatus::Loaded && saved.grade);
  CHECK(savedValues(saved.grade->graph, id));
  // A new App proves restoration from disk, without reusing live instances.
  App reopened;
  CHECK(openPath(reopened, photo) && !reopened.isPhotoProtected());
  CHECK(restoredValues(*findNode(reopened, id)) && pixels(reopened));
  CHECK(selectNode(reopened, id));
  const auto log = ui.inspector(reopened, "");
  CHECK(log.find("visiblePersistent") != std::string::npos && log.find("visibleTransient") != std::string::npos);
  CHECK(log.find("hiddenPersistent") == std::string::npos && log.find("hiddenTransient") == std::string::npos);
  const auto filtered = ui.inspector(reopened, "hidden");
  CHECK(filtered.find("hiddenPersistent") == std::string::npos && filtered.find("hiddenTransient") == std::string::npos);
  CHECK(openPath(reopened, photo)); // Production same-photo save-before-reopen.
  CHECK(restoredValues(*findNode(reopened, id)) && pixels(reopened));

  CHECK(savePreset(app, preset));
  PersistGrade grade;
  CHECK(loadPresetFile(preset, grade, error) && savedValues(grade.graph, id));
  App replaced, appended;
  CHECK(openDestination(replaced, "replace.png") && loadPresetDialog(replaced, false, preset));
  CHECK(restoredValues(*findNode(replaced, id)) && pixels(replaced));
  CHECK(openDestination(appended, "append.png") && loadPresetDialog(appended, true, preset));
  CHECK(appended.documentOutput.nodeId != id);
  CHECK(restoredValues(*findNode(appended, appended.documentOutput.nodeId)) && pixels(appended));

  CHECK(copyGrade(app));
  PersistTransfer transfer;
  CHECK(decodeTransferPayload(ui.clipboard, transfer, error));
  CHECK(savedValues(std::get<PersistGrade>(transfer).graph, id));
  App gradePaste;
  CHECK(openDestination(gradePaste, "grade-paste.png") && pasteFromClipboard(gradePaste));
  CHECK(restoredValues(*findNode(gradePaste, id)) && pixels(gradePaste));
  CHECK(copySelectedNode(app));
  CHECK(decodeTransferPayload(ui.clipboard, transfer, error));
  const auto &fragment = std::get<PersistFragment>(transfer);
  CHECK(fragment.nodes.size() == 1 && fragment.nodes[0].paramsJson == record(grade.graph, id).paramsJson);
  App nodePaste;
  CHECK(openDestination(nodePaste, "node-paste.png") && pasteFromClipboard(nodePaste));
  CHECK(nodePaste.documentOutput.nodeId != id);
  CHECK(restoredValues(*findNode(nodePaste, nodePaste.documentOutput.nodeId)) && pixels(nodePaste));
  std::puts("ok  OFX persistence: four visibility/persistence combinations, real grade save/reopen, preset Replace/Append, grade/node clipboard and expected pixels");
  std::puts("ok  OFX Inspector: hidden persistent and transient parameters stay hidden, including search");
  return true;
}

bool nonpersistentRestoreGuards(Plugin &plugin) {
  Files files; App app;
  CHECK(addNode(app, plugin.index));
  const auto photo = files.path("protected.png");
  Image input; input.w = input.h = 1; input.px = {0.25f, 0.5f, 0.75f, 1.0f};
  CHECK(writeImage(input, photo, {RgbGamut::Rec709, TransferFunction::Linear}));
  PersistGrade grade;
  CHECK(captureGrade(app, grade));
  const auto id = *app.selectedNodeId();
  // The graph-native contract rejects known non-persistent saved values;
  // it must not silently apply or drop them as an old-file compatibility path.
  for (const char *name : {"visibleTransient", "hiddenTransient"}) {
    auto invalid = grade;
    for (auto &node : invalid.graph.nodes) if (node.id == id.value) node.paramsJson[name] = "7";
    std::string json, error;
    PersistFile file; file.grade = invalid;
    CHECK(encodeGraphFile(file, json, error)); // Codec has no installed metadata.
    const auto path = files.path(name);
    { std::ofstream out(path); out << json; CHECK(out.good()); }
    App destination;
    CHECK(addNativeExposureNode(destination));
    const auto original = destination.documentOutput;
    auto *processor = findNode(destination, original.nodeId)->processor.get();
    CHECK(!loadPresetDialog(destination, false, path));
    CHECK(destination.documentOutput == original && findNode(destination, original.nodeId)->processor.get() == processor);
    CHECK(destination.getStatus().find(std::string("Non-persistent installed parameter: ") + name) != std::string::npos);

    const auto sidecar = inputSidecarPath(photo);
    { std::ofstream out(sidecar); out << json; CHECK(out.good()); }
    App protectedPhoto;
    CHECK(openPath(protectedPhoto, photo) && protectedPhoto.isPhotoProtected());
    CHECK(protectedPhoto.persistenceWarning.find(std::string("Non-persistent installed parameter: ") + name) != std::string::npos);
    CHECK(!saveCurrentInputSidecar(protectedPhoto));
    std::ifstream in(sidecar);
    CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == json);
  }
  std::puts("ok  OFX non-persistent values: installed transient restore refusal preserves the destination");
  return true;
}

bool historyReconstruction(Plugin &plugin) {
  App app;
  CHECK(addNativeExposureNode(app)); const auto native = *app.selectedNodeId();
  CHECK(addNode(app, plugin.index)); const auto id = *app.selectedNodeId();
  CHECK(setNodeParameterValue(app, id, "visiblePersistent", 5.0));
  app.nodePositions[id.value] = {-17.5, 29};
  document_detail::GradeSnapshot snapshot;
  CHECK(document_detail::captureGradeSnapshot(app, snapshot));
  const int live = plugin.live;
  const auto *original = findNode(app, id)->processor.get();
  const auto *originalNative = findNode(app, native)->processor.get();
  // Failure after a native processor was staged cannot replace either owner.
  plugin.createStatus = kOfxStatFailed;
  CHECK(!document_detail::restoreGradeSnapshot(app, snapshot));
  CHECK(app.getStatus().find("Could not reconstruct working processor") != std::string::npos);
  CHECK(plugin.live == live && plugin.invalidDestroys == 0);
  CHECK(findNode(app, id)->processor.get() == original && findNode(app, native)->processor.get() == originalNative);
  CHECK(app.documentOutput == snapshot.grade.graph.documentOutput && app.selectedNodeId() == id);
  CHECK(app.nodePositions.at(id.value).x == -17.5 && app.nodePositions.at(id.value).y == 29);
  // Normal grade replacement retains its existing unavailable-plugin policy.
  CHECK(applyGrade(app, snapshot.grade) && findNode(app, id)->isMissingProcessor());
  CHECK(plugin.live == live - 1);
  plugin.createStatus = kOfxStatOK;
  CHECK(document_detail::restoreGradeSnapshot(app, snapshot));
  CHECK(plugin.live == live && parameter(*findNode(app, id), "visiblePersistent").value == ParameterValue(5.0));
  CHECK(findNode(app, id)->fixedInputs.at(ports::image) == (OutputRef{native, ports::image}));
  CHECK(cache(*findNode(app, id)).visibleAtCreate == 5 && cache(*findNode(app, id)).notifications == 0);
  // A non-null instance alone is insufficient: it must retain the expected
  // identifier. Simulate a plugin changing identity during creation.
  const char *expectedIdentifier = plugin.plugin.pluginIdentifier;
  plugin.inspectInitialValues = [&](OfxParamSetHandle) {
    plugin.plugin.pluginIdentifier = "org.rawnode.selftest.unexpected-identity";
  };
  const auto *beforeIdentityFailure = findNode(app, id)->processor.get();
  const bool acceptedWrongIdentity = document_detail::restoreGradeSnapshot(app, snapshot);
  plugin.inspectInitialValues = {};
  plugin.plugin.pluginIdentifier = expectedIdentifier;
  CHECK(!acceptedWrongIdentity && plugin.live == live &&
        findNode(app, id)->processor.get() == beforeIdentityFailure);
  // Plugins may legitimately alter a parameter during CreateInstance. The
  // history path must accept it and must not apply a second restoration.
  plugin.adjustGainOnCreate = true;
  CHECK(document_detail::restoreGradeSnapshot(app, snapshot));
  const auto &node = *findNode(app, id);
  CHECK(parameter(node, "visiblePersistent").value == ParameterValue(6.0));
  CHECK(cache(node).visibleAtCreate == 5 && cache(node).gain == 5 && cache(node).notifications == 0);
  auto samples = std::make_shared<Image>(); samples->w = samples->h = 1;
  samples->px = {0.25f, -0.5f, 2.0f, 0.375f};
  const auto result = evaluateGraph({app.nodes, app.primarySource, app.documentOutput}, app.documentOutput,
                                   {EvaluationPurpose::Preview, 1, 1, 1, 1}, samples);
  // +0 EV native followed by the plugin's private gain 5: exact binary fractions.
  CHECK(result.state == EvaluationState::Available &&
        std::get<ImageValue>(result.value)->px == (std::vector<float>{1.25f, -2.5f, 10, 0.375f}));
  plugin.adjustGainOnCreate = false;
  // Preserve the established strict parameter validation in history replay too.
  auto malformed = snapshot;
  for (auto &record : malformed.grade.graph.nodes) if (record.id == id.value) record.paramsJson["visiblePersistent"] = "false";
  const auto *working = node.processor.get();
  CHECK(!document_detail::restoreGradeSnapshot(app, malformed));
  CHECK(findNode(app, id)->processor.get() == working && plugin.live == live);
  return true;
}

bool cachedGainFiveReopen(Plugin &plugin) {
  Files files;
  const auto photo = files.path("cached-gain.png");
  Image input; input.w = input.h = 1; input.px = {0.25f, 0.5f, 0.75f, 1.0f};
  CHECK(writeImage(input, photo, {RgbGamut::Rec709, TransferFunction::Linear}));
  App original;
  CHECK(openPath(original, photo) && addNode(original, plugin.index));
  const auto id = *original.selectedNodeId();
  CHECK(parameter(*findNode(original, id), "visiblePersistent").value == ParameterValue(1.0));
  CHECK(cache(*findNode(original, id)).visibleAtCreate == 1.0);
  CHECK(setNodeParameterValue(original, id, "visiblePersistent", 5.0));
  CHECK(saveCurrentInputSidecar(original));
  const int creates = plugin.creates;
  App reopened;
  CHECK(openPath(reopened, photo) && !reopened.isPhotoProtected());
  CHECK(plugin.creates == creates + 1);
  const auto &node = *findNode(reopened, id);
  CHECK(parameter(node, "visiblePersistent").value == ParameterValue(5.0));
  CHECK(cache(node).visibleAtCreate == 5.0 && cache(node).gain == 5.0);
  CHECK(cache(node).notifications == 0);
  auto samples = std::make_shared<Image>();
  samples->w = samples->h = 1; samples->px = {0.25f, -0.5f, 2.0f, 0.375f};
  const auto result = evaluateGraph({reopened.nodes, reopened.primarySource, reopened.documentOutput}, reopened.documentOutput,
                                   {EvaluationPurpose::Preview, 1, 1, 1, 1}, samples);
  CHECK(result.state == EvaluationState::Available && result.diagnostics.empty());
  const auto *image = std::get_if<ImageValue>(&result.value);
  // Exact binary fractions times integer gain 5 need no numerical tolerance.
  CHECK(image && *image && (*image)->px == (std::vector<float>{1.25f, -2.5f, 10.0f, 0.375f}));
  CHECK(setNodeStrength(reopened, id, .5));
  const auto mixed = evaluateGraph({reopened.nodes, reopened.primarySource, reopened.documentOutput}, reopened.documentOutput,
                                  {EvaluationPurpose::Preview, 1, 1, 1, 1}, samples);
  // 50% between I and 5I is 3I, through the ordinary OFX processor path.
  CHECK(mixed.state == EvaluationState::Available && std::get<ImageValue>(mixed.value)->px ==
        (std::vector<float>{.75f, -1.5f, 6.0f, .375f}));
  CHECK(setNodeStrength(reopened, id, 1));
  // Replay performs one restoration mutation and no post-creation private sync.
  // A subsequent full capture may record the effective live parameters and
  // truncate redo; this is the accepted trade-off for avoiding a second capture.
  CHECK(addNativeExposureNode(reopened));
  const auto historySize = reopened.history.size(), snapshotMemory = reopened.history.bytes();
  int mutations = 0;
  RenderRuntimeTestAccess::observe(reopened.renderer, &mutations, [](void *context, auto event) noexcept {
    if (event == RenderRuntimeTestAccess::Event::MutationCompleted) ++*static_cast<int *>(context);
  });
  plugin.adjustGainOnCreate = true;
  const bool replayed = reopened.history.undo(reopened);
  plugin.adjustGainOnCreate = false;
  CHECK(replayed && mutations == 1 && !reopened.history.hasUnrecordedEdit() && reopened.history.canRedo());
  CHECK(reopened.history.bytes() == snapshotMemory && cache(*findNode(reopened, id)).syncs == 0);
  CHECK(parameter(*findNode(reopened, id), "visiblePersistent").value == ParameterValue(6.0));
  const auto *owner = findNode(reopened, id)->processor.get();
  CHECK(reopened.history.recordCompletedEdit(reopened));
  CHECK(reopened.history.size() == historySize && !reopened.history.canRedo() && reopened.history.cursor() == 1);
  CHECK(findNode(reopened, id)->processor.get() == owner && cache(*findNode(reopened, id)).gain == 5.0);

  // Colour-only history keeps the original processor initial values. Copying
  // the visible gain 6 instead would change this plugin's cached render gain.
  plugin.adjustGainOnCreate = true;
  CHECK(reopened.history.undo(reopened));
  const auto syncs = cache(*findNode(reopened, id)).syncs;
  const auto beforeOutput = mutations;
  const ColorEncoding output{RgbGamut::DisplayP3, TransferFunction::Linear};
  CHECK(setOutputEncoding(reopened, output));
  CHECK(mutations == beforeOutput && cache(*findNode(reopened, id)).syncs == syncs);
  CHECK(reopened.history.undo(reopened) && reopened.history.redo(reopened));
  plugin.adjustGainOnCreate = false;
  CHECK(reopened.outputEncoding == output && !reopened.history.hasUnrecordedEdit());
  CHECK(parameter(*findNode(reopened, id), "visiblePersistent").value == ParameterValue(6.0));
  CHECK(cache(*findNode(reopened, id)).gain == 5.0 && cache(*findNode(reopened, id)).syncs == 0);
  const auto colourReplay = evaluateGraph({reopened.nodes, reopened.primarySource, reopened.documentOutput}, reopened.documentOutput,
                                        {EvaluationPurpose::Preview, 1, 1, 1, 1}, samples);
  CHECK(colourReplay.state == EvaluationState::Available &&
        std::get<ImageValue>(colourReplay.value)->px == (std::vector<float>{1.25f, -2.5f, 10.0f, 0.375f}));
  RenderRuntimeTestAccess::observe(reopened.renderer, nullptr, nullptr);
  std::puts("ok  OFX initial values: saved gain 5 read by the real parameter suite during CreateInstance, cached gain 5, exact pixels, no change notifications");
  return true;
}

bool initialValueValidationAndLifecycle(Plugin &plugin) {
  App app;
  CHECK(addNode(app, plugin.index));
  const auto id = *app.selectedNodeId();
  CHECK(setNodeParameterValue(app, id, "visiblePersistent", 5.0));
  auto graph = captureGraph({app.nodes, app.primarySource, app.documentOutput});
  for (auto &node : graph.nodes) if (node.id == id.value) {
    node.paramsJson.erase("hiddenPersistent"); // Missing persistent values keep defaults.
    node.paramsJson.erase("privateText");
  }
  {
    auto restored = document_detail::restoreGraph(graph);
    const auto &node = restored.nodes.back();
    CHECK(parameter(node, "hiddenPersistent").value == ParameterValue(1.0));
    CHECK(parameter(node, "privateText").value == ParameterValue(std::string()));
    CHECK(cache(node).visibleAtCreate == 5.0 && cache(node).hiddenAtCreate == 1.0);
    CHECK(cache(node).notifications == 0);
  }
  // The plugin may change an initial value itself. Never restore over it again.
  plugin.adjustGainOnCreate = true;
  {
    auto restored = document_detail::restoreGraph(graph);
    const auto &node = restored.nodes.back();
    CHECK(cache(node).visibleAtCreate == 5.0 && cache(node).gain == 5.0);
    CHECK(parameter(node, "visiblePersistent").value == ParameterValue(6.0));
    CHECK(cache(node).notifications == 0);
  }
  plugin.adjustGainOnCreate = false;
  // Unwinding a later invalid node destroys only the successfully created one.
  {
    auto partial = graph;
    auto invalid = graph.nodes.back();
    invalid.id = "invalid-initial-values";
    invalid.paramsJson["visiblePersistent"] = "false";
    partial.nodes.push_back(std::move(invalid));
    const int creates = plugin.creates, destroys = plugin.destroys, live = plugin.live;
    bool rejected = false;
    try { (void)document_detail::restoreGraph(partial); }
    catch (const std::runtime_error &) { rejected = true; }
    CHECK(rejected && plugin.creates == creates + 1 && plugin.destroys == destroys + 1 && plugin.live == live);
  }
  // Reject invalid installed values before any plugin lifecycle action.
  const int creates = plugin.creates, destroys = plugin.destroys, live = plugin.live;
  for (const auto &invalid : {"\"5\"", "1e999", "[5]"}) {
    auto bad = graph;
    for (auto &node : bad.nodes) if (node.id == id.value) node.paramsJson["visiblePersistent"] = invalid;
    bool rejected = false;
    try { (void)document_detail::restoreGraph(bad); }
    catch (const std::runtime_error &) { rejected = true; }
    CHECK(rejected && plugin.creates == creates && plugin.destroys == destroys && plugin.live == live);
  }
  bool threw = false;
  try {
    (void)OfxProcessor::create(plugin.index, [](Processor &prepared) {
      prepared.setParameterValue("visiblePersistent", 5.0); // Even notify=true is silent until created.
      throw std::runtime_error("Abort parameter preparation");
    });
  } catch (const std::runtime_error &) { threw = true; }
  CHECK(threw && plugin.creates == creates && plugin.destroys == destroys && plugin.live == live);
  CHECK(plugin.preCreationNotifications == 0);
  plugin.createStatus = kOfxStatFailed;
  CHECK(!OfxProcessor::create(plugin.index));
  CHECK(plugin.creates == creates + 1 && plugin.destroys == destroys && plugin.live == live);
  const auto original = app.documentOutput;
  auto *processor = findNode(app, id)->processor.get();
  CHECK(!addNode(app, plugin.index));
  CHECK(app.documentOutput == original && findNode(app, id)->processor.get() == processor);
  {
    auto restored = document_detail::restoreGraph(graph);
    const auto &missing = restored.nodes.back();
    CHECK(missing.isMissingProcessor() && missing.preservedParamsJson.at("visiblePersistent") == "5");
  }
  CHECK(plugin.destroys == destroys && plugin.live == live && plugin.invalidDestroys == 0);
  plugin.createStatus = kOfxStatReplyDefault;
  {
    auto prepared = OfxProcessor::create(plugin.index, [](Processor &processor) {
      processor.setParameterValue("visiblePersistent", 5.0);
    });
    CHECK(prepared);
    auto *state = static_cast<Plugin::Cache *>(prepared->effect()->props.m.at(kOfxPropInstanceData)[0].p);
    CHECK(state->visibleAtCreate == 5.0 && state->notifications == 0);
    CHECK(plugin.live == live + 1);
  }
  CHECK(plugin.destroys == destroys + 1 && plugin.live == live && plugin.invalidDestroys == 0);
  CHECK(plugin.preCreationNotifications == 0);
  plugin.createStatus = kOfxStatOK;
  std::puts("ok  OFX construction: missing defaults, no second restore, silent preparation, validation aborts, failed creation, missing processor retention and balanced destruction");
  std::puts("ok  OFX initialisation: no BeginInstanceChanged, InstanceChanged or EndInstanceChanged before successful creation, including notify=true preparation");
  return true;
}

bool dynamicChoiceRestoration() {
  Plugin plugin;
  plugin.plugin.pluginIdentifier = "org.rawnode.selftest.dynamic-choice";
  Files files;
  const auto photo = files.path("dynamic-choice.png"), preset = files.path("choice.rawnode.json");
  OfxParamSetHandle descriptor = nullptr;
  effects().getParamSet(reinterpret_cast<OfxImageEffectHandle>(gPlugins[plugin.index].descriptor.get()), &descriptor);
  OfxPropertySetHandle descriptorOptions = nullptr;
  CHECK(parameters().paramDefine(descriptor, kOfxParamTypeChoice, "dynamicChoice", &descriptorOptions) == kOfxStatOK);
  int optionCount = -1;
  CHECK(properties().propGetDimension(descriptorOptions, kOfxParamPropChoiceOption, &optionCount) == kOfxStatOK && optionCount == 0);

  int observed = -1, replacement = -1, populateCount = 3;
  bool suiteOK = true;
  plugin.inspectInitialValues = [&](OfxParamSetHandle params) {
    OfxParamHandle choice = nullptr;
    OfxPropertySetHandle options = nullptr;
    suiteOK = parameters().paramGetHandle(params, "dynamicChoice", &choice, &options) == kOfxStatOK &&
              parameters().paramGetValue(choice, &observed) == kOfxStatOK;
    const char *labels[] = {"First", "Second", "Third"};
    for (int i = 0; i < populateCount; ++i)
      suiteOK &= properties().propSetString(options, kOfxParamPropChoiceOption, i, labels[i]) == kOfxStatOK;
    if (replacement >= 0) suiteOK &= parameters().paramSetValue(choice, replacement) == kOfxStatOK;
  };

  Image input; input.w = input.h = 1; input.px = {0.25f, 0.5f, 0.75f, 1.0f};
  CHECK(writeImage(input, photo, {RgbGamut::Rec709, TransferFunction::Linear}));
  App original;
  CHECK(openPath(original, photo) && addNode(original, plugin.index) && suiteOK && observed == 0);
  const auto id = *original.selectedNodeId();
  CHECK(setNodeParameterValue(original, id, "dynamicChoice", 2));
  findNode(original, id)->preservedParamsJson["future"] = unknownJson;
  CHECK(saveCurrentInputSidecar(original));
  PersistFile saved; std::string error;
  CHECK(readGraphSidecar(inputSidecarPath(photo), saved, error) == SidecarReadStatus::Loaded && saved.grade);
  CHECK(record(saved.grade->graph, id).paramsJson.at("dynamicChoice") == "2");
  {
    const int creates = plugin.creates;
    App reopened;
    CHECK(openPath(reopened, photo) && !reopened.isPhotoProtected());
    CHECK(suiteOK && observed == 2 && plugin.creates == creates + 1);
    const auto &node = *findNode(reopened, id);
    const auto choice = parameter(node, "dynamicChoice");
    CHECK(choice.value == ParameterValue(2) && choice.choices == (std::vector<std::string>{"First", "Second", "Third"}));
    CHECK(node.preservedParamsJson.at("future") == unknownJson && cache(node).notifications == 0);
    CHECK(properties().propGetDimension(descriptorOptions, kOfxParamPropChoiceOption, &optionCount) == kOfxStatOK && optionCount == 0);
  }
  // Menus may also append to a partial descriptor list during creation.
  properties().propSetString(descriptorOptions, kOfxParamPropChoiceOption, 0, "First");
  {
    auto restored = document_detail::restoreGraph(saved.grade->graph);
    CHECK(suiteOK && observed == 2 && parameter(restored.nodes.back(), "dynamicChoice").choices.size() == 3);
  }
  properties().propReset(descriptorOptions, kOfxParamPropChoiceOption);
  replacement = 1;
  {
    auto restored = document_detail::restoreGraph(saved.grade->graph);
    CHECK(suiteOK && observed == 2 && parameter(restored.nodes.back(), "dynamicChoice").value == ParameterValue(1));
    CHECK(record(captureGraph({restored.nodes, restored.primarySource, restored.output}), id).paramsJson.at("dynamicChoice") == "1");
  }
  // Invalid plugin results and a still-empty instance menu cannot be published.
  for (bool empty : {false, true}) {
    populateCount = empty ? 0 : 3;
    replacement = empty ? -1 : 3;
    const int creates = plugin.creates, destroys = plugin.destroys, live = plugin.live;
    bool rejected = false;
    try { (void)document_detail::restoreGraph(saved.grade->graph); }
    catch (const std::runtime_error &) { rejected = true; }
    CHECK(rejected && plugin.creates == creates + 1 && plugin.destroys == destroys + 1 && plugin.live == live);
  }
  populateCount = 3;
  replacement = -1;
  CHECK(savePreset(original, preset));
  App destination;
  const auto destinationPhoto = files.path("destination.png");
  CHECK(writeImage(input, destinationPhoto, {RgbGamut::Rec709, TransferFunction::Linear}));
  CHECK(openPath(destination, destinationPhoto) && addNativeExposureNode(destination));
  CHECK(saveCurrentInputSidecar(destination));
  const auto output = destination.documentOutput;
  auto *processor = findNode(destination, output.nodeId)->processor.get();
  const auto readText = [](const std::string &path) {
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  const auto destinationSidecar = inputSidecarPath(destinationPhoto);
  const auto destinationBytes = readText(destinationSidecar);
  CHECK(!destinationBytes.empty());
  // Even a plugin that replaces an invalid saved index with 0 must not hide it.
  replacement = 0;
  for (const char *value : {"3", "-1", "1.5", "\"2\"", "true", "2147483648", "\"Third\""}) {
    auto invalid = saved;
    for (auto &node : invalid.grade->graph.nodes) if (node.id == id.value) node.paramsJson["dynamicChoice"] = value;
    std::string json;
    CHECK(encodeGraphFile(invalid, json, error));
    { std::ofstream out(preset); out << json; CHECK(out.good()); }
    const int creates = plugin.creates, destroys = plugin.destroys, live = plugin.live;
    CHECK(!loadPresetDialog(destination, false, preset));
    CHECK(destination.documentOutput == output && findNode(destination, output.nodeId)->processor.get() == processor);
    CHECK(readText(destinationSidecar) == destinationBytes);
    const int created = std::strcmp(value, "3") == 0 ? 1 : 0;
    CHECK(plugin.creates == creates + created && plugin.destroys == destroys + created && plugin.live == live);
    const auto sidecar = inputSidecarPath(photo);
    { std::ofstream out(sidecar); out << json; CHECK(out.good()); }
    App protectedPhoto;
    CHECK(openPath(protectedPhoto, photo) && protectedPhoto.isPhotoProtected());
    CHECK(protectedPhoto.persistenceWarning.find("Invalid parameter value: dynamicChoice") != std::string::npos);
    CHECK(!saveCurrentInputSidecar(protectedPhoto) && readText(sidecar) == json);
    CHECK(plugin.creates == creates + 2 * created && plugin.destroys == destroys + 2 * created && plugin.live == live);
  }
  replacement = -1;
  const auto validPreset = files.path("valid-choice.rawnode.json");
  CHECK(savePreset(original, validPreset) && loadPresetDialog(destination, false, validPreset));
  CHECK(suiteOK && observed == 2 && parameter(*findNode(destination, id), "dynamicChoice").value == ParameterValue(2));
  CHECK(plugin.preCreationNotifications == 0 && plugin.invalidDestroys == 0);
  std::puts("ok  OFX dynamic choices: saved index 2 available during creation, instance menus, plugin edits, strict rejection, balanced post-create cleanup and unchanged protected sidecars/preset destinations");
  return true;
}

bool parameterGestureFrames(Plugin &plugin) {
  OfxParamSetHandle descriptor = nullptr;
  effects().getParamSet(reinterpret_cast<OfxImageEffectHandle>(gPlugins[plugin.index].descriptor.get()), &descriptor);
  OfxPropertySetHandle trigger = nullptr;
  CHECK(parameters().paramDefine(descriptor, kOfxParamTypePushButton, "trigger", &trigger) == kOfxStatOK);
  // A label distinct from intVector lets filtering expose exactly this row.
  for (auto &param : gPlugins[plugin.index].descriptor->params)
    if (param->name == "vector") properties().propSetString(H(&param->props), kOfxPropLabel, 0, "Coordinates");
    else if (param->name == "integer") {
      properties().propSetDouble(H(&param->props), kOfxParamPropMin, 0, -100);
      properties().propSetDouble(H(&param->props), kOfxParamPropMax, 0, 100);
      properties().propSetDouble(H(&param->props), kOfxParamPropDisplayMin, 0, -20);
      properties().propSetDouble(H(&param->props), kOfxParamPropDisplayMax, 0, 20);
    }
  Files files; Ui ui; App app;
  Image image; image.w = image.h = 1; image.px = {.25f, -.5f, 2, .375f};
  const auto photo = files.path("gestures.png");
  CHECK(writeImage(image, photo, {RgbGamut::Rec709, TransferFunction::Linear}) && openPath(app, photo));
  CHECK(addNode(app, plugin.index)); const auto id = *app.selectedNodeId();
  plugin.syncCacheOnCapture = true;
  ui.inspector(app, "text"); ui.tick(app);
  ui.click(app, {ui.item.Min.x + 20, ui.item.GetCenter().y});
  const auto stringSize = app.history.size(); const auto syncs = cache(*findNode(app, id)).syncs;
  for (const char c : std::string("hello")) {
    ImGui::GetIO().AddInputCharacter(c); ui.tick(app);
    CHECK(app.history.size() == stringSize && cache(*findNode(app, id)).syncs == syncs);
  }
  ui.key(app, ImGuiKey_Enter);
  CHECK(app.history.size() == stringSize + 1 && cache(*findNode(app, id)).syncs == syncs + 1);
  CHECK(parameter(*findNode(app, id), "text").value == ParameterValue(std::string("hello")));
  CHECK(app.history.undo(app) && parameter(*findNode(app, id), "text").value == ParameterValue(std::string()));
  CHECK(app.history.redo(app) && parameter(*findNode(app, id), "text").value == ParameterValue(std::string("hello")));

  ui.inspector(app, "text"); ui.tick(app);
  ui.click(app, {ui.item.Min.x + 20, ui.item.GetCenter().y}); ui.type(app, "cancelled"); ui.key(app, ImGuiKey_Escape);
  CHECK(parameter(*findNode(app, id), "text").value == ParameterValue(std::string("hello")) && app.history.size() == stringSize + 1);
  ui.inspector(app, "Coordinates"); ui.tick(app);
  const auto start = ui.item.GetCenter();
  ImGui::GetIO().AddMousePosEvent(start.x, start.y); ui.tick(app);
  ImGui::GetIO().AddMouseButtonEvent(0, true); ui.tick(app);
  const auto vectorSize = app.history.size(); const auto vectorSyncs = cache(*findNode(app, id)).syncs;
  for (int i = 1; i <= 20; ++i) {
    ImGui::GetIO().AddMousePosEvent(start.x + 3 * i, start.y); ui.tick(app);
    CHECK(app.history.size() == vectorSize && cache(*findNode(app, id)).syncs == vectorSyncs);
  }
  ImGui::GetIO().AddMouseButtonEvent(0, false); ui.tick(app);
  const auto vector = parameter(*findNode(app, id), "vector").value;
  CHECK(app.history.size() == vectorSize + 1 && std::get<std::vector<double>>(vector)[2] > 0);
  CHECK(app.history.undo(app) && std::get<std::vector<double>>(parameter(*findNode(app, id), "vector").value)[2] == 0);
  CHECK(app.history.redo(app) && parameter(*findNode(app, id), "vector").value == vector);

  ui.inspector(app, "integer"); ui.tick(app);
  const auto numberSize = app.history.size();
  ui.click(app, {ui.reset.x + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x, ui.item.GetCenter().y});
  ui.tick(app); ui.type(app, "7");
  CHECK(parameter(*findNode(app, id), "integer").value == ParameterValue(0));
  ui.key(app, ImGuiKey_Enter);
  CHECK(parameter(*findNode(app, id), "integer").value == ParameterValue(7) && app.history.size() == numberSize + 1);
  ui.click(app, {ui.reset.x + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x, ui.item.GetCenter().y});
  ui.tick(app); ui.type(app, "9"); ui.key(app, ImGuiKey_Escape);
  CHECK(parameter(*findNode(app, id), "integer").value == ParameterValue(7) && app.history.size() == numberSize + 1);

  ui.click(app, {ui.reset.x + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x, ui.item.GetCenter().y});
  ui.tick(app); ui.type(app, "8");
  Param *integer = nullptr;
  for (auto &param : static_cast<OfxProcessor *>(findNode(app, id)->processor.get())->effect()->params) if (param->name == "integer") integer = param.get();
  CHECK(integer); properties().propSetInt(H(&integer->props), kOfxParamPropEnabled, 0, 0); ui.tick(app);
  CHECK(parameter(*findNode(app, id), "integer").value == ParameterValue(7) && !app.parameterGesture && app.history.size() == numberSize + 1);
  properties().propSetInt(H(&integer->props), kOfxParamPropEnabled, 0, 1);
  ui.inspector(app, "boolean"); ui.tick(app); const auto booleanSize = app.history.size();
  ui.click(app, {ui.item.Min.x + 5, ui.item.GetCenter().y});
  CHECK(parameter(*findNode(app, id), "boolean").value == ParameterValue(true) && app.history.size() == booleanSize + 1);
  ui.click(app, ui.reset);
  CHECK(parameter(*findNode(app, id), "boolean").value == ParameterValue(false) && app.history.size() == booleanSize + 2);
  ui.inspector(app, "choice"); ui.tick(app); const auto choiceSize = app.history.size();
  ui.click(app, {ui.item.Min.x + 20, ui.item.GetCenter().y});
  ui.key(app, ImGuiKey_End); ui.key(app, ImGuiKey_Enter);
  CHECK(parameter(*findNode(app, id), "choice").value == ParameterValue(1) && app.history.size() == choiceSize + 1);
  ui.inspector(app, "trigger"); ui.tick(app); const auto buttonSize = app.history.size();
  ui.click(app, ui.item.GetCenter()); CHECK(app.history.size() == buttonSize); // Unrepresentable activation is a no-op.
  plugin.pushChangesPersistent = true;
  ui.click(app, ui.item.GetCenter()); plugin.pushChangesPersistent = false;
  CHECK(app.history.size() == buttonSize + 1 && parameter(*findNode(app, id), "visiblePersistent").value == ParameterValue(2.0));
  CHECK(app.history.undo(app) && parameter(*findNode(app, id), "visiblePersistent").value == ParameterValue(1.0));
  CHECK(app.history.redo(app) && parameter(*findNode(app, id), "visiblePersistent").value == ParameterValue(2.0));
  // Metadata-only completion never enters the plugin, even under export ownership.
  const auto metadataSyncs = cache(*findNode(app, id)).syncs;
  {
    auto exporting = app.renderer.acquireExport(); CHECK(bool(exporting));
    CHECK(ui::moveGraphNode(app, id, {-10, 25}) && app.history.recordMetadataChange(app));
    CHECK(cache(*findNode(app, id)).syncs == metadataSyncs);
  }
  using Command = ui::ApplicationCommand;
  const ui::ProcessorIdentity processor{"ofx", plugin.plugin.pluginIdentifier};
  const auto scalar = [&](Command kind, const char *parameter, std::optional<double> amount = std::nullopt) {
    ui::CommandStep step(kind);
    step.operand = ui::ScalarCommandOperand{{processor, parameter}, amount};
    return step;
  };
  const auto notifications = cache(*findNode(app, id)).notifications;
  const auto resetInteger = scalar(Command::ResetParameter, "integer");
  CHECK(ui::executeCommands(app, {scalar(Command::SetValue, "integer", 35), scalar(Command::Increase, "integer")}));
  CHECK(parameter(*findNode(app, id), "integer").value == ParameterValue(36));
  CHECK(cache(*findNode(app, id)).notifications == notifications + 6); // Begin, Changed, End for each write.
  CHECK(ui::executeCommands(app, {scalar(Command::SetValue, "integer", 36)}));
  CHECK(cache(*findNode(app, id)).notifications == notifications + 6);
  CHECK(!ui::executeCommands(app, {scalar(Command::SetValue, "integer", 0.5), resetInteger}));
  CHECK(!ui::executeCommands(app, {scalar(Command::SetValue, "integer", 1e30)}));
  CHECK(parameter(*findNode(app, id), "integer").value == ParameterValue(36));
  CHECK(ui::executeCommands(app, {resetInteger}) && parameter(*findNode(app, id), "integer").value == ParameterValue(0));
  CHECK(!ui::executeCommands(app, {scalar(Command::Increase, "hiddenPersistent")}));

  // A disabled parameter on the selected instance must fail even if its peer
  // has the same identity and an editable parameter with that ID.
  CHECK(addNode(app, plugin.index));
  const auto duplicate = *app.selectedNodeId();
  auto *effect = static_cast<OfxProcessor *>(selectedNode(app)->processor.get())->effect();
  auto *gain = findParam(effect, "visiblePersistent");
  CHECK(gain);
  properties().propSetInt(H(&gain->props), kOfxParamPropEnabled, 0, 0);
  CHECK(!ui::executeCommands(app, {scalar(Command::SetValue, "visiblePersistent", 0.5)}));
  CHECK(app.selectedNodeId() == duplicate && parameter(*findNode(app, id), "visiblePersistent").value == ParameterValue(2.0));
  properties().propSetInt(H(&gain->props), kOfxParamPropEnabled, 0, 1);
  const auto fallback = parameter(*selectedNode(app), "visiblePersistent");
  CHECK(fallback.min == 0 && fallback.max == 1 && fallback.displayMin == 0 && fallback.displayMax == 1);
  ui.inspector(app, "visiblePersistent");
  const float pitch = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x;
  ui.click(app, {ui.reset.x + 2 * pitch, ui.reset.y});
  CHECK(parameter(*selectedNode(app), "visiblePersistent").value == ParameterValue(0.99));
  CHECK(ui::executeCommands(app, {scalar(Command::Increase, "visiblePersistent")}));
  CHECK(parameter(*selectedNode(app), "visiblePersistent").value == ParameterValue(1.0));
  CHECK(ui::executeCommands(app, {scalar(Command::SetValue, "visiblePersistent", 2.0)}));
  CHECK(parameter(*selectedNode(app), "visiblePersistent").value == ParameterValue(1.0));
  properties().propSetDouble(H(&gain->props), kOfxParamPropIncrement, 0, 0.25);
  CHECK(ui::executeCommands(app, {scalar(Command::Decrease, "visiblePersistent")}));
  CHECK(parameter(*selectedNode(app), "visiblePersistent").value == ParameterValue(0.75));
  CHECK(ui.inspector(app, "visiblePersistent").find("0.750") != std::string::npos);

  CHECK(addNativeExposureNode(app));
  const auto exposure = *app.selectedNodeId();
  CHECK(setNodeParameterValue(app, exposure, "exposure", 7.0) && app.history.recordCompletedEdit(app));
  CHECK(selectNode(app, duplicate));
  ui::CommandStep adjustExposure(Command::AdjustValue);
  adjustExposure.operand = ui::ScalarCommandOperand{{{"native", "rawnode.native.exposure"}, "exposure"}, 0.1};
  const auto size = app.history.size();
  CHECK(ui::executeCommands(app, {adjustExposure, scalar(Command::SetValue, "visiblePersistent", 0.5)}));
  CHECK(app.selectedNodeId() == duplicate && app.history.size() == size + 2);
  CHECK(parameter(*findNode(app, exposure), "exposure").value == ParameterValue(7.1));
  CHECK(parameter(*selectedNode(app), "visiblePersistent").value == ParameterValue(0.5));
  CHECK(app.history.undo(app));
  CHECK(parameter(*findNode(app, duplicate), "visiblePersistent").value == ParameterValue(0.75));
  CHECK(parameter(*findNode(app, exposure), "exposure").value == ParameterValue(7.1));
  CHECK(app.history.undo(app) && parameter(*findNode(app, exposure), "exposure").value == ParameterValue(7.0));

  auto &io = ImGui::GetIO();
  io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
  app.tex = 1; app.texW = app.texH = 1;
  app.keyboardBindings = ui::KeyboardBindings{
      {ImGuiKey_E, {scalar(Command::AdjustWhileHeld, "integer", 3)}},
      {ImGuiKey_C, {scalar(Command::AdjustWhileHeld, "integer")}}};
  const auto frame = [&] {
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({20, 20}); ImGui::SetNextWindowSize({600, 700});
    ImGui::Begin("OFX persistence Preview", nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    drawPreviewPanel(app, [](App &) {});
    ImGui::End();
    ImGui::EndFrame();
  };
  const auto wheel = [&](float delta) { io.AddMouseWheelEvent(0, delta); frame(); };
  const auto press = [&](ImGuiKey key, bool down) { io.AddKeyEvent(key, down); frame(); };
  const auto integerValue = [&] { return parameter(*findNode(app, duplicate), "integer").value; };
  CHECK(selectNode(app, duplicate) && integerValue() == ParameterValue(0) && app.history.reset(app));
  frame();
  io.AddMousePosEvent(320, 370); frame();
  press(ImGuiKey_E, true);
  wheel(.75f);
  CHECK(integerValue() == ParameterValue(0) && app.previewZoom == 1);
  press(ImGuiKey_UpArrow, true); press(ImGuiKey_UpArrow, false);
  CHECK(integerValue() == ParameterValue(3));
  wheel(.5f);
  CHECK(integerValue() == ParameterValue(6) && app.history.size() == 1);
  press(ImGuiKey_E, false);
  CHECK(app.history.size() == 2 && app.history.undo(app) && integerValue() == ParameterValue(0));

  app.keyboardBindings->front().commands.front() = scalar(Command::AdjustWhileHeld, "integer", .5);
  press(ImGuiKey_E, true);
  press(ImGuiKey_UpArrow, true); press(ImGuiKey_UpArrow, false);
  wheel(2);
  press(ImGuiKey_E, false);
  CHECK(integerValue() == ParameterValue(0) && app.history.canRedo() && app.previewZoom == 1 &&
        app.shortcutFailure == "An integer parameter requires a whole step.");

  press(ImGuiKey_C, true);
  wheel(-.75f);
  CHECK(integerValue() == ParameterValue(0)); // The previous fractional remainder ended with its hold.
  wheel(-.25f);
  CHECK(integerValue() == ParameterValue(-1));
  wheel(-200);
  CHECK(integerValue() == ParameterValue(-100));
  auto *instance = static_cast<OfxProcessor *>(findNode(app, duplicate)->processor.get())->effect();
  properties().propSetInt(H(&findParam(instance, "integer")->props), kOfxParamPropEnabled, 0, 0);
  frame();
  CHECK(app.history.size() == 2 && !app.parameterGesture);
  selectNode(app, id);
  wheel(1);
  CHECK(parameter(*findNode(app, id), "integer").value == ParameterValue(0) &&
        app.selectedNodeId() == id && app.previewZoom == 1);
  press(ImGuiKey_C, false);
  plugin.syncCacheOnCapture = false;
  std::puts("ok  OFX ImGui gestures: string/vector/numeric/choice/bool/reset/button grouping, one sync at completion, metadata exclusion");
  return true;
}

bool typedInitialValues(Plugin &plugin) {
  OfxParamSetHandle descriptor = nullptr;
  effects().getParamSet(reinterpret_cast<OfxImageEffectHandle>(gPlugins[plugin.index].descriptor.get()), &descriptor);
  for (const auto &definition : std::vector<std::pair<const char *, const char *>>{
           {"integer", kOfxParamTypeInteger}, {"boolean", kOfxParamTypeBoolean},
           {"choice", kOfxParamTypeChoice}, {"text", kOfxParamTypeString},
           {"vector", kOfxParamTypeDouble3D}, {"intVector", kOfxParamTypeInteger2D}}) {
    OfxPropertySetHandle props = nullptr;
    CHECK(parameters().paramDefine(descriptor, definition.second, definition.first, &props) == kOfxStatOK);
    if (std::strcmp(definition.first, "choice") == 0) {
      properties().propSetString(props, kOfxParamPropChoiceOption, 0, "First");
      properties().propSetString(props, kOfxParamPropChoiceOption, 1, "Second");
    }
  }
  App app;
  CHECK(addNode(app, plugin.index));
  const auto id = *app.selectedNodeId();
  auto graph = captureGraph({app.nodes, app.primarySource, app.documentOutput});
  for (auto &node : graph.nodes) if (node.id == id.value) {
    node.paramsJson["integer"] = "-7";
    node.paramsJson["boolean"] = "true";
    node.paramsJson["choice"] = "1";
    node.paramsJson["text"] = jsonStringValue(privateText);
    node.paramsJson["privateText"] = jsonStringValue(privateText);
    node.paramsJson["vector"] = "[-0.5,0.25,2]";
    node.paramsJson["intVector"] = "[-3,4]";
  }
  bool observed = false;
  plugin.inspectInitialValues = [&](OfxParamSetHandle params) {
    int integer = 0, boolean = 0, choice = 0, x = 0, y = 0;
    double r = 0, g = 0, b = 0;
    char *text = nullptr, *custom = nullptr;
    observed = parameters().paramGetValue(paramHandle(params, "integer"), &integer) == kOfxStatOK && integer == -7 &&
        parameters().paramGetValue(paramHandle(params, "boolean"), &boolean) == kOfxStatOK && boolean == 1 &&
        parameters().paramGetValue(paramHandle(params, "choice"), &choice) == kOfxStatOK && choice == 1 &&
        parameters().paramGetValue(paramHandle(params, "vector"), &r, &g, &b) == kOfxStatOK && r == -0.5 && g == 0.25 && b == 2 &&
        parameters().paramGetValue(paramHandle(params, "intVector"), &x, &y) == kOfxStatOK && x == -3 && y == 4 &&
        parameters().paramGetValue(paramHandle(params, "text"), &text) == kOfxStatOK && text && text == privateText &&
        parameters().paramGetValue(paramHandle(params, "privateText"), &custom) == kOfxStatOK && custom && custom == privateText;
  };
  {
    auto restored = document_detail::restoreGraph(graph);
    CHECK(observed);
    const auto captured = captureGraph({restored.nodes, restored.primarySource, restored.output});
    CHECK(record(captured, id).paramsJson == record(graph, id).paramsJson);
  }
  plugin.inspectInitialValues = {};
  for (const auto &invalid : std::vector<std::pair<const char *, const char *>>{
           {"integer", "1.5"}, {"integer", "2147483648"}, {"boolean", "1"},
           {"choice", "2"}, {"choice", "\"Second\""}, {"text", "5"}, {"privateText", "false"},
           {"vector", "[1,2]"}, {"vector", "[1,2,1e999]"}, {"intVector", "[1.5,2]"}}) {
    const int creates = plugin.creates, destroys = plugin.destroys;
    auto bad = graph;
    for (auto &node : bad.nodes) if (node.id == id.value) node.paramsJson[invalid.first] = invalid.second;
    bool rejected = false;
    try { (void)document_detail::restoreGraph(bad); }
    catch (const std::runtime_error &) { rejected = true; }
    // Integral choice membership is deferred; JSON/type errors still abort before creation.
    const int created = std::strcmp(invalid.first, "choice") == 0 && std::strcmp(invalid.second, "2") == 0 ? 1 : 0;
    CHECK(rejected && plugin.creates == creates + created && plugin.destroys == destroys + created);
  }
  std::puts("ok  OFX initial typed values: integer, boolean, static choice, floating/integer vectors, string and hidden custom values use the real suite; strict refusal before publication");
  return true;
}

const OfxParameterSuiteV1 &params() {
  return *static_cast<const OfxParameterSuiteV1 *>(gOfxHost.fetchSuite(gOfxHost.host, kOfxParameterSuite, 1));
}
const OfxPropertySuiteV1 &props() {
  return *static_cast<const OfxPropertySuiteV1 *>(gOfxHost.fetchSuite(gOfxHost.host, kOfxPropertySuite, 1));
}

struct PrivateState {
  double hiddenGain = 1;
  bool deferred = false, safe = true;
  int syncs = 0;
  OfxStatus status = kOfxStatOK;
  RenderRuntime *runtime = nullptr;
  std::thread::id controlThread = std::this_thread::get_id();
};
PrivateState &privateState(Effect *effect) {
  void *data = nullptr;
  props().propGetPointer(H(&effect->props), kOfxPropInstanceData, 0, &data);
  return *static_cast<PrivateState *>(data);
}
Effect *effect(Node &node) { return static_cast<OfxProcessor *>(node.processor.get())->effect(); }
OfxPropertySetHandle paramSet(Effect *effect) {
  OfxPropertySetHandle properties = nullptr;
  params().paramSetGetPropertySet(reinterpret_cast<OfxParamSetHandle>(effect), &properties);
  return properties;
}
OfxParamHandle paramHandle(Effect *effect, const char *id) {
  OfxParamHandle param = nullptr;
  params().paramGetHandle(reinterpret_cast<OfxParamSetHandle>(effect), id, &param, nullptr);
  return param;
}

// Reuse the persistence descriptor, but keep a deferred private gain separate
// from its saved hidden parameter. All callback reads/writes use real OFX suites.
// Fresh instances read current parameters during Render to isolate capture.
// cachedSyncRoundTrips separately covers creation-cache/synchronisation integration.
struct SyncPlugin : Plugin {
  SyncPlugin() {
    plugin.pluginIdentifier = "org.rawnode.selftest.private-sync";
    plugin.mainEntry = [](const char *action, const void *handle, OfxPropertySetHandle in, OfxPropertySetHandle out) {
      auto *instance = static_cast<Effect *>(const_cast<void *>(handle));
      if (!std::strcmp(action, kOfxActionCreateInstance))
        return props().propSetPointer(H(&instance->props), kOfxPropInstanceData, 0, new PrivateState);
      if (!std::strcmp(action, kOfxActionDestroyInstance)) {
        delete &privateState(instance);
        return kOfxStatOK;
      }
      if (!std::strcmp(action, kOfxActionSyncPrivateData)) {
        auto &state = privateState(instance);
        ++state.syncs;
        state.safe &= !in && !out && std::this_thread::get_id() == state.controlThread;
        if (state.runtime) {
          const auto ownership = RenderRuntimeTestAccess::snapshot(*state.runtime);
          state.safe &= ownership.mutationDepth > 0 && !ownership.previewBusy && !ownership.exportBusy;
        }
        if (state.status == kOfxStatReplyDefault) return state.status;
        // This setter takes gValueMutex. Calling the action under that lock
        // deadlocks. Even a failed action writes a partial live value first.
        if (state.deferred && params().paramSetValue(paramHandle(instance, "hiddenPersistent"), state.hiddenGain))
          return kOfxStatFailed;
        return state.status;
      }
      if (!std::strcmp(action, kOfxImageEffectActionRender)) {
        double visible = 0, hidden = 0;
        params().paramGetValue(paramHandle(instance, "visiblePersistent"), &visible);
        params().paramGetValue(paramHandle(instance, "hiddenPersistent"), &hidden);
        const auto &state = privateState(instance);
        const float gain = float(visible * (state.deferred ? state.hiddenGain : hidden));
        for (int i = 0; i < instance->w * instance->h * 4; ++i)
          instance->dst[i] = instance->src[i] * (i % 4 == 3 ? 1.0f : gain);
        return kOfxStatOK;
      }
      return kOfxStatReplyDefault;
    };
  }
};

void defer(App &app, Node &node, double hiddenGain) {
  auto &state = privateState(effect(node));
  state.hiddenGain = hiddenGain;
  state.deferred = true;
  state.runtime = &app.renderer;
}
std::string contents(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
bool syncValues(const PersistGraph &graph, const NodeId &id, const char *hidden) {
  CHECK(record(graph, id).paramsJson.at("visiblePersistent") == "2");
  CHECK(record(graph, id).paramsJson.at("hiddenPersistent") == hidden);
  return true;
}
bool syncRoundTrips(SyncPlugin &plugin) {
  Files files; Ui ui; App app;
  const auto photo = files.path("sync.png"), preset = files.path("sync-preset.rawnode.json");
  Image input; input.w = input.h = 1; input.px = {0.25f, 0.5f, 0.75f, 1};
  CHECK(writeImage(input, photo, {RgbGamut::Rec709, TransferFunction::Linear}) && openPath(app, photo));
  CHECK(addNode(app, plugin.index));
  const auto id = *app.selectedNodeId(); auto &node = *findNode(app, id);
  CHECK(setNodeParameterValue(app, id, "visiblePersistent", 2.0));
  CHECK(setNodeParameterValue(app, id, "hiddenPersistent", 3.0));
  defer(app, node, 5);
  auto &state = privateState(effect(node));
  const auto historySyncs = state.syncs; // Add Processor already captured its completed edit.
  // Without sync the parameters say gain 6, while the live private gain is 10.
  CHECK(parameter(node, "hiddenPersistent").value == ParameterValue(3.0) && pixels(app, 10));
  ui.inspector(app, "");
  CHECK(state.syncs == historySyncs + 0); // Inspector/ordinary reads must remain cheap.
  CHECK(saveCurrentInputSidecar(app));
  PersistFile saved; std::string error;
  CHECK(readGraphSidecar(inputSidecarPath(photo), saved, error) == SidecarReadStatus::Loaded && saved.grade);
  CHECK(syncValues(saved.grade->graph, id, "5"));
  CHECK(state.syncs == historySyncs + 1 && state.safe);
  App reopened;
  CHECK(openPath(reopened, photo) && parameter(*findNode(reopened, id), "hiddenPersistent").value == ParameterValue(5.0));
  CHECK(pixels(reopened, 10)); // (.25,-.5,2,.375) -> (2.5,-5,20,.375).

  defer(app, node, 7);
  CHECK(savePreset(app, preset) && state.syncs == historySyncs + 2 && state.safe);
  PersistGrade grade;
  CHECK(loadPresetFile(preset, grade, error) && syncValues(grade.graph, id, "7"));
  const auto destination = [&](App &target, const char *name) {
    const auto path = files.path(name);
    return writeImage(input, path, {RgbGamut::Rec709, TransferFunction::Linear}) && openPath(target, path);
  };
  App presetTarget;
  CHECK(destination(presetTarget, "preset.png") && loadPresetDialog(presetTarget, false, preset));
  CHECK(parameter(*findNode(presetTarget, id), "hiddenPersistent").value == ParameterValue(7.0) && pixels(presetTarget, 14));

  defer(app, node, 11);
  CHECK(copyGrade(app) && state.syncs == historySyncs + 3 && state.safe);
  PersistTransfer transfer;
  CHECK(decodeTransferPayload(ui.clipboard, transfer, error));
  CHECK(syncValues(std::get<PersistGrade>(transfer).graph, id, "11"));
  App gradeTarget;
  CHECK(destination(gradeTarget, "grade.png") && pasteFromClipboard(gradeTarget));
  CHECK(parameter(*findNode(gradeTarget, id), "hiddenPersistent").value == ParameterValue(11.0) && pixels(gradeTarget, 22));

  defer(app, node, 13);
  CHECK(copySelectedNode(app) && state.syncs == historySyncs + 4 && state.safe);
  CHECK(decodeTransferPayload(ui.clipboard, transfer, error));
  CHECK(std::get<PersistFragment>(transfer).nodes.front().paramsJson.at("hiddenPersistent") == "13");
  App nodeTarget;
  CHECK(destination(nodeTarget, "node.png") && pasteFromClipboard(nodeTarget));
  CHECK(parameter(*findNode(nodeTarget, nodeTarget.documentOutput.nodeId), "hiddenPersistent").value == ParameterValue(13.0));
  CHECK(pixels(nodeTarget, 26));

  // Automatic same-photo save-before-reopen destroys the original instance.
  defer(app, node, 17);
  CHECK(openPath(app, photo));
  CHECK(parameter(*findNode(app, id), "hiddenPersistent").value == ParameterValue(17.0) && pixels(app, 34));
  defer(app, *findNode(app, id), 19);
  CHECK(preparePhotoDeparture(app)); // Same boundary used by close/shutdown.
  App departed;
  CHECK(openPath(departed, photo));
  CHECK(parameter(*findNode(departed, id), "hiddenPersistent").value == ParameterValue(19.0) && pixels(departed, 38));
  std::puts("ok  OFX private sync: stale private/parameter state, sidecar reopen, automatic save, preset and grade/node clipboard with independent pixels");
  return true;
}

bool syncFlagsAndCaptures(SyncPlugin &plugin) {
  for (int flag : {-1, 0, 1}) {
    App app; CHECK(addNode(app, plugin.index));
    const auto id = *app.selectedNodeId(); auto &node = *findNode(app, id);
    auto *instance = effect(node); auto &state = privateState(instance);
    CHECK(setNodeParameterValue(app, id, "visiblePersistent", 2.0));
    CHECK(setNodeParameterValue(app, id, "hiddenPersistent", 3.0));
    defer(app, node, 5);
    // Decoys prove the flag is read from the parameter-set instance only.
    props().propSetInt(H(&instance->props), kOfxPropParamSetNeedsSyncing, 0, 0);
    props().propSetInt(H(&findParam(instance, "hiddenPersistent")->props), kOfxPropParamSetNeedsSyncing, 0, 0);
    if (flag >= 0) props().propSetInt(paramSet(instance), kOfxPropParamSetNeedsSyncing, 0, flag);
    PersistGrade grade;
    CHECK(captureGrade(app, grade));
    CHECK(syncValues(grade.graph, id, flag == 0 ? "3" : "5") && state.syncs == (flag == 0 ? 0 : 1) && state.safe);
    int actual = -1;
    const auto status = props().propGetInt(paramSet(instance), kOfxPropParamSetNeedsSyncing, 0, &actual);
    CHECK(flag < 0 ? status == kOfxStatErrUnknown : status == kOfxStatOK && actual == 0);
    defer(app, node, 7); // Do not reassert the flag yet.
    CHECK(captureGrade(app, grade) && state.syncs == (flag < 0 ? 2 : flag));
    CHECK(syncValues(grade.graph, id, flag < 0 ? "7" : flag == 0 ? "3" : "5"));
    if (flag >= 0) {
      props().propSetInt(paramSet(instance), kOfxPropParamSetNeedsSyncing, 0, 1);
      CHECK(captureGrade(app, grade) && syncValues(grade.graph, id, "7"));
      CHECK(props().propGetInt(paramSet(instance), kOfxPropParamSetNeedsSyncing, 0, &actual) == kOfxStatOK && actual == 0);
    }
    // ReplyDefault is the specified successful no-op for unsupported actions.
    state.status = kOfxStatReplyDefault;
    props().propSetInt(paramSet(instance), kOfxPropParamSetNeedsSyncing, 0, 1);
    const auto calls = state.syncs;
    CHECK(captureGrade(app, grade) && state.syncs == calls + 1);
    CHECK(props().propGetInt(paramSet(instance), kOfxPropParamSetNeedsSyncing, 0, &actual) == kOfxStatOK && actual == 0);
  }

  App app; CHECK(addNode(app, plugin.index));
  const auto first = *app.selectedNodeId();
  CHECK(addNode(app, plugin.index)); const auto second = *app.selectedNodeId();
  auto &a = *findNode(app, first); auto &b = *findNode(app, second);
  defer(app, a, 5); defer(app, b, 7);
  setNodeEnabled(app, second, false); // Disabled nodes still need capture.
  PersistFragment fragment; std::vector<std::string> warnings;
  CHECK(captureNodeFragment(app, {second, first}, fragment, warnings));
  CHECK(fragment.nodes[0].paramsJson.at("hiddenPersistent") == "7" && fragment.nodes[1].paramsJson.at("hiddenPersistent") == "5");
  auto &as = privateState(effect(a)); auto &bs = privateState(effect(b));
  CHECK(as.syncs == 1 && bs.syncs == 1 && as.safe && bs.safe);
  PersistFragment single; defer(app, a, 11);
  CHECK(captureNodeFragment(app, {first}, single, warnings));
  CHECK(single.nodes.size() == 1 && single.nodes.front().paramsJson.at("hiddenPersistent") == "11");
  CHECK(as.syncs == 2 && bs.syncs == 1);
  // Low-level detached graph/V2 captures borrow explicit execution exclusion.
  app.nodePositions.clear();
  document_detail::DocumentMutation ownership(app);
  defer(app, a, 13);
  const auto output = app.documentOutput;
  app.documentOutput = {app.primarySource, ports::image}; // Both processors are unreachable.
  CHECK(record(captureGraph({app.nodes, app.primarySource, app.documentOutput}), first).paramsJson.at("hiddenPersistent") == "13");
  CHECK(as.syncs == 3 && bs.syncs == 2);
  app.documentOutput = output;
  defer(app, a, 17);
  CHECK(captureChain(app).nodes[0].paramsJson.at("hiddenPersistent") == "17");
  CHECK(as.syncs == 4 && bs.syncs == 3 && as.safe && bs.safe);
  std::puts("ok  OFX private sync: absent/0/1 parameter-set flags, clearing, ReplyDefault, one action per captured node, fragments and low-level captures");
  return true;
}

bool failedSyncPreservesCaptures(SyncPlugin &plugin) {
  Files files; Ui ui; App app;
  const auto photo = files.path("failure.png"), preset = files.path("valid-preset.rawnode.json");
  const auto newPreset = files.path("failed-preset.rawnode.json");
  Image input; input.w = input.h = 1; input.px = {0.25f, 0.5f, 0.75f, 1};
  CHECK(writeImage(input, photo, {RgbGamut::Rec709, TransferFunction::Linear}) && openPath(app, photo));
  CHECK(addNode(app, plugin.index)); const auto id = *app.selectedNodeId(); auto &node = *findNode(app, id);
  CHECK(setNodeParameterValue(app, id, "visiblePersistent", 2.0));
  defer(app, node, 5);
  CHECK(saveCurrentInputSidecar(app) && savePreset(app, preset) && copyGrade(app));
  const auto sidecar = inputSidecarPath(photo), validSidecar = contents(sidecar), validPreset = contents(preset);
  const auto validClipboard = ui.clipboard;
  PersistGrade grade; CHECK(captureGrade(app, grade));
  document_detail::GradeSnapshot history; CHECK(document_detail::captureGradeSnapshot(app, history));
  const auto availability = history.processorAvailability;
  std::string original, error; CHECK(encodeTransferPayload(grade, original, error));
  auto &state = privateState(effect(node));
  for (const auto status : {kOfxStatFailed, kOfxStatErrFatal}) {
    state.status = status; defer(app, node, 23);
    props().propSetInt(paramSet(effect(node)), kOfxPropParamSetNeedsSyncing, 0, 1);
    CHECK(!saveCurrentInputSidecar(app, &error));
    CHECK(error.find("SyncPrivateData") != std::string::npos && error.find(plugin.plugin.pluginIdentifier) != std::string::npos);
    CHECK(contents(sidecar) == validSidecar && !app.persistenceWarning.empty());
    CHECK(parameter(node, "hiddenPersistent").value == ParameterValue(23.0)); // Callback did run a setter before failure.
    int flag = 0;
    CHECK(props().propGetInt(paramSet(effect(node)), kOfxPropParamSetNeedsSyncing, 0, &flag) == kOfxStatOK && flag == 1);
    bool confirmed = false;
    CHECK(!savePreset(app, preset, [&](const auto &) { confirmed = true; return true; }) && !confirmed);
    CHECK(contents(preset) == validPreset && !savePreset(app, newPreset) && !fs::exists(newPreset));
    CHECK(!copyGrade(app) && ui.clipboard == validClipboard);
    CHECK(!copySelectedNode(app) && ui.clipboard == validClipboard);
    CHECK(!captureGrade(app, grade));
    CHECK(!document_detail::captureGradeSnapshot(app, history));
    CHECK(history.processorAvailability == availability);
    std::string historyAfter; CHECK(encodeTransferPayload(history.grade, historyAfter, error) && historyAfter == original);
    std::string after; CHECK(encodeTransferPayload(grade, after, error) && after == original);
    PersistFragment fragment; fragment.positions["untouched"] = {1, 2};
    std::vector<std::string> warnings{"untouched"};
    CHECK(!captureNodeFragment(app, {id}, fragment, warnings));
    CHECK(fragment.nodes.empty() && fragment.positions.count("untouched") && warnings == std::vector<std::string>{"untouched"});
    CHECK(!openPath(app, photo) && findNode(app, id) == &node && contents(sidecar) == validSidecar);
    CHECK(state.safe && !preparePhotoDeparture(app) && contents(sidecar) == validSidecar);
  }
  state.status = kOfxStatOK;
  CHECK(saveCurrentInputSidecar(app) && app.persistenceWarning.empty());
  App reopened; CHECK(openPath(reopened, photo) && pixels(reopened, 46));
  std::puts("ok  OFX private sync failures: partial callback writes cannot publish sidecar/preset/clipboard or replace capture outputs; retry succeeds");
  return true;
}

bool historyCaptureFailureAndMemory(SyncPlugin &plugin) {
  Files files; App app;
  const auto photo = files.path("history-ofx.png");
  Image image; image.w = image.h = 1; image.px = {.25f, .5f, .75f, 1};
  CHECK(writeImage(image, photo, {RgbGamut::Rec709, TransferFunction::Linear}) && openPath(app, photo));
  CHECK(addNode(app, plugin.index)); const auto id = *app.selectedNodeId();
  CHECK(setOutputEncoding(app, {RgbGamut::DisplayP3, TransferFunction::Linear}));
  CHECK(app.history.undo(app) && app.history.canRedo());
  auto &state = privateState(effect(*findNode(app, id)));
  const auto *owner = findNode(app, id)->processor.get();
  const auto size = app.history.size(), cursor = app.history.cursor(), memory = app.history.bytes();
  state.status = kOfxStatFailed;
  defer(app, *findNode(app, id), 5);
  setNodeEnabled(app, id, false); // Live edit succeeds; its capture fails after a plugin write.
  CHECK(findNode(app, id)->processor.get() == owner && !findNode(app, id)->enabled);
  CHECK(app.history.size() == size && app.history.cursor() == cursor && app.history.bytes() == memory);
  CHECK(app.history.hasUnrecordedEdit() && !app.history.undo(app) && !app.history.redo(app));
  CHECK(state.safe && parameter(*findNode(app, id), "hiddenPersistent").value == ParameterValue(5.0));
  state.status = kOfxStatOK;
  CHECK(app.history.recordCompletedEdit(app) && !app.history.hasUnrecordedEdit());
  CHECK(!app.history.canRedo() && app.history.size() == size); // Old colour redo is discarded only now.
  CHECK(app.history.undo(app) && findNode(app, id)->enabled);
  CHECK(app.history.redo(app) && !findNode(app, id)->enabled);
  CHECK(app.outputEncoding == (ColorEncoding{RgbGamut::Rec709, TransferFunction::SRGB}));
  {
    Ui ui;
    App donor;
    using Command = ui::ApplicationCommand;
    CHECK(addNativeExposureNode(donor) && copySelectedNode(donor) && selectNode(app, id));
    auto &pasteState = privateState(effect(*findNode(app, id)));
    pasteState.status = kOfxStatFailed;
    defer(app, *findNode(app, id), 6);
    CHECK(!ui::executeCommands(app, {Command::Paste, Command::Inspector}));
    CHECK(app.nodes.size() == 3 && app.history.hasUnrecordedEdit() && app.showRight);
    CHECK(app.shortcutFailure == "Step 1 (Paste): Did not complete");
    pasteState.status = kOfxStatOK;
    CHECK(app.history.recordCompletedEdit(app));
  }
  CHECK(setNodeParameterValue(app, id, "privateText", std::string(2 * 1024 * 1024, 'a')));
  document_detail::GradeSnapshot large;
  CHECK(document_detail::captureGradeSnapshot(app, large));
  const auto measured = GradeHistory::snapshotBytes(large);
  CHECK(measured >= 2 * 1024 * 1024);
  std::printf("history measurement: OFX with 2 MiB persistent custom payload = %zu accounted bytes\n", measured);
  app.history = GradeHistory{100, 2 * measured}; CHECK(app.history.reset(app));
  for (const char fill : {'b', 'c', 'd'}) {
    CHECK(setNodeParameterValue(app, id, "privateText", std::string(2 * 1024 * 1024, fill)));
    CHECK(app.history.recordCompletedEdit(app) && app.history.bytes() <= 2 * measured && app.history.size() <= 2);
  }
  CHECK(app.history.undo(app) && !app.history.undo(app) && app.history.redo(app));
  CHECK(std::get<std::string>(parameter(*findNode(app, id), "privateText").value) == std::string(2 * 1024 * 1024, 'd'));
  std::puts("ok  Grade history OFX: partial sync failure preserves cursor/owners, pauses traversal, retries safely and bounds large custom data");
  return true;
}

bool cachedSyncRoundTrips() {
  Plugin plugin;
  plugin.plugin.pluginIdentifier = "org.rawnode.selftest.cached-sync";
  plugin.syncCacheOnCapture = true;
  Files files; Ui ui;
  const auto photo = files.path("cached-sync.png"), away = files.path("away.png");
  Image input; input.w = input.h = 1; input.px = {0.25f, 0.5f, 0.75f, 1};
  const auto makePhoto = [&](const std::string &path) {
    return writeImage(input, path, {RgbGamut::Rec709, TransferFunction::Linear});
  };
  CHECK(makePhoto(photo) && makePhoto(away));
  App original;
  CHECK(openPath(original, photo) && addNode(original, plugin.index));
  const auto id = *original.selectedNodeId();
  CHECK(setNodeParameterValue(original, id, "visiblePersistent", 5.0));
  CHECK(cache(*findNode(original, id)).gain == 5.0);
  CHECK(saveCurrentInputSidecar(original) && cache(*findNode(original, id)).syncs == 2);
  const auto savedGainFive = [&](const std::string &path, const NodeId &nodeId) {
    PersistFile file; std::string error;
    CHECK(readGraphSidecar(inputSidecarPath(path), file, error) == SidecarReadStatus::Loaded && file.grade);
    const auto &gain = record(file.grade->graph, nodeId).paramsJson.at("visiblePersistent");
    if (gain != "5") std::fprintf(stderr, "OFX cached-sync saved gain: expected 5, got %s\n", gain.c_str());
    CHECK(gain == "5");
    return true;
  };
  const auto initialGainFive = [&](const App &app, const NodeId &nodeId) {
    const auto *node = findNode(app, nodeId);
    return node && parameter(*node, "visiblePersistent").value == ParameterValue(5.0) &&
           parameter(*node, "hiddenPersistent").value == ParameterValue(1.0) &&
           cache(*node).visibleAtCreate == 5.0 && cache(*node).gain == 5.0 &&
           cache(*node).notifications == 0;
  };
  CHECK(savedGainFive(photo, id));

  App reopened;
  CHECK(openPath(reopened, photo) && !reopened.isPhotoProtected());
  const bool initialised = initialGainFive(reopened, id);
  const bool rendered = pixels(reopened, 5); // (.25,-.5,2,.375) -> (1.25,-2.5,10,.375).
  CHECK(cache(*findNode(reopened, id)).syncs == 1);
  // Delay the cache/pixel assertions until automatic resaving has run. Reversing
  // creation order must demonstrate saved-value loss (5 -> 1), not just a bad cache.
  CHECK(openPath(reopened, away));
  CHECK(savedGainFive(photo, id));
  CHECK(initialised && rendered);

  App source;
  CHECK(openPath(source, photo) && initialGainFive(source, id) && pixels(source, 5));
  CHECK(selectNode(source, id));
  for (bool nodeCopy : {false, true}) {
    const auto destination = files.path(nodeCopy ? "cached-node.png" : "cached-grade.png");
    CHECK(makePhoto(destination));
    CHECK(nodeCopy ? copySelectedNode(source) : copyGrade(source));
    CHECK(cache(*findNode(source, id)).syncs == (nodeCopy ? 3 : 2));
    PersistTransfer transfer; std::string error;
    CHECK(decodeTransferPayload(ui.clipboard, transfer, error));
    const auto &saved = nodeCopy ? std::get<PersistFragment>(transfer).nodes.front()
                                : record(std::get<PersistGrade>(transfer).graph, id);
    CHECK(saved.paramsJson.at("visiblePersistent") == "5");
    App pasted;
    CHECK(openPath(pasted, destination) && pasteFromClipboard(pasted));
    const auto pastedId = pasted.documentOutput.nodeId;
    CHECK(nodeCopy ? pastedId != id : pastedId == id);
    CHECK(initialGainFive(pasted, pastedId) && pixels(pasted, 5));
    CHECK(cache(*findNode(pasted, pastedId)).syncs == 1);
    CHECK(saveCurrentInputSidecar(pasted));
    CHECK(cache(*findNode(pasted, pastedId)).syncs == 2 && savedGainFive(destination, pastedId));
    CHECK(openPath(pasted, away) && savedGainFive(destination, pastedId));
    App destinationReopened;
    CHECK(openPath(destinationReopened, destination));
    CHECK(initialGainFive(destinationReopened, pastedId) && pixels(destinationReopened, 5));
  }
  // A full-grade clipboard read must also leave the original photograph safe
  // when navigation later saves the live source without any intervening edit.
  CHECK(openPath(source, away) && savedGainFive(photo, id));
  std::puts("ok  OFX combined restore/sync: CreateInstance reads saved gain 5, cached rendering, unedited navigation and grade/node clipboard destination resaving retain 5 and exact pixels");
  return true;
}
bool exportRestoredOfx(Plugin &plugin) {
  Files files;
  const auto first = files.path("first.png"), second = files.path("second.png"), folder = files.path("output");
  CHECK(fs::create_directory(folder));
  const ColorEncoding linear{RgbGamut::Rec709, TransferFunction::Linear};
  constexpr float sample = 32.0f / 255.0f;
  double gain = 2.0;
  for (const auto &photo : {first, second}) {
    App editor;
    CHECK(writeImage({{sample, sample, sample, 1.0f}, 1, 1}, photo, linear));
    CHECK(openPath(editor, photo) && addNode(editor, plugin.index));
    CHECK(setNodeParameterValue(editor, *editor.selectedNodeId(), "visiblePersistent", gain));
    CHECK(setOutputEncoding(editor, linear) && saveCurrentInputSidecar(editor));
    gain *= 2.0;
  }
  const int creates = plugin.creates, destroys = plugin.destroys;
  App app;
  for (const auto &photo : {first, second}) {
    FilmstripEntry entry; entry.path = photo;
    app.filmstrip.push_back(std::move(entry));
    app.filmstripSelection.insert(photo);
  }
  app.exportFormat = 0;
  ExportSession session(app, ExportScope::Selected, folder, ExistingExport::Skip);
  CHECK(session.running());
  for (int item = 1; item <= 2; ++item) {
    session.advance();
    CHECK(plugin.live == 1 && plugin.creates == creates + item && plugin.destroys == destroys + item - 1);
    app.renderer.joinExport();
    session.advance();
    // Observe destruction before the next control-thread dispatch.
    CHECK(plugin.live == 0 && plugin.destroys == destroys + item);
    CHECK(session.running() == (item == 1) && session.results().size() == size_t(item) &&
          session.results().back().outcome == ExportOutcome::Exported);
  }
  CHECK(plugin.lifecycleOnControlThread && app.path.empty() && app.renderer.canEditParameters());
  Image image; ColorEncoding encoding; bool raw = false;
  CHECK(loadImage(files.path("output/first.png"), image, encoding, raw) && encoding == linear);
  CHECK(image.px[0] == 64.0f / 255.0f && image.px[3] == 1.0f);
  CHECK(loadImage(files.path("output/second.png"), image, encoding, raw) && encoding == linear);
  CHECK(image.px[0] == 128.0f / 255.0f && image.px[3] == 1.0f);
  return true;
}
}  // namespace

bool testOfxPersistence() {
  if (!cachedSyncRoundTrips()) return false;
  Plugin plugin;
  const bool passed = historyReconstruction(plugin) && dynamicChoiceRestoration() && cachedGainFiveReopen(plugin) && productionRoundTrips(plugin) &&
                      nonpersistentRestoreGuards(plugin) && initialValueValidationAndLifecycle(plugin) &&
                      typedInitialValues(plugin) && parameterGestureFrames(plugin) && exportRestoredOfx(plugin);
  CHECK(plugin.live == 0 && plugin.invalidDestroys == 0 && plugin.preCreationNotifications == 0);
  if (!passed) return false;
  SyncPlugin sync;
  return syncRoundTrips(sync) && syncFlagsAndCaptures(sync) && failedSyncPreservesCaptures(sync) &&
         historyCaptureFailureAndMemory(sync);
}
