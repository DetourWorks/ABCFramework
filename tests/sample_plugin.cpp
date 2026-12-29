#include <abc/brand_abi_aliases.hpp>
#include <abc/brand_config.hpp>

#include <cstring>
#include <string>

namespace {

using namespace abc::abi;

constexpr StringViewV1 MakeView(const char* s) noexcept {
    std::size_t n = 0;
    while (s[n] != '\0') ++n;
    return StringViewV1{s, n};
}

constexpr StatusV1 MakeStatus(std::uint32_t code, const char* msg = nullptr) noexcept {
    return StatusV1{code, 0, msg ? MakeView(msg) : StringViewV1{nullptr, 0}};
}

struct SamplePluginState {
    const HostApiV1* host{};
    const ConfigServiceV1* config{};
    const LocalizationServiceV1* i18n{};
    const IpcServiceV1* ipc{};
    const ProfileServiceV1* profile{};
    const JsonServiceV1* json{};
    GenerationHandleV1 config_schema{};
    GenerationHandleV1 ipc_endpoint{};
    bool started{};
    int updates{};
};

StatusV1 ABC_CALL OnIpcPing(
    void* /*user*/, const IpcRequestContextV1* /*ctx*/,
    ByteSpanV1 request, MutableByteSpanV1 response, std::size_t* response_size) {
    if (!response_size) return MakeStatus(kSTATUS_V1_INVALID_ARGUMENT, "null response_size");
    std::string reply = "pong:";
    if (request.data && request.size > 0) {
        reply.append(reinterpret_cast<const char*>(request.data), request.size);
    }
    *response_size = reply.size();
    if (!response.data || response.size < reply.size()) {
        return MakeStatus(kSTATUS_V1_BUFFER_TOO_SMALL, "small buffer");
    }
    std::memcpy(response.data, reply.data(), reply.size());
    return MakeStatus(kSTATUS_V1_OK);
}

StatusV1 ABC_CALL OnLoad(const HostApiV1* host, void** plugin_context) {
    if (!host || !host->query_service || !plugin_context) {
        return MakeStatus(kSTATUS_V1_INVALID_ARGUMENT, "invalid host");
    }
    auto* state = new SamplePluginState{};
    state->host = host;

    // 1. Localization service
    const void* raw_i18n = nullptr;
    const std::string i18n_id = ABC_SERVICE_ID("localization");
    if (host->query_service(host->host_context, {i18n_id.data(), i18n_id.size()}, 1, &raw_i18n).code != kSTATUS_V1_OK ||
        !raw_i18n) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "localization unavailable");
    }
    state->i18n = static_cast<const LocalizationServiceV1*>(raw_i18n);
    char lbuf[128]{};
    std::size_t lsize = sizeof(lbuf);
    if (state->i18n->translate(state->i18n->user, MakeView("window.title"), MakeView("Sample Plugin"),
                               nullptr, 0, lbuf, &lsize).code != kSTATUS_V1_OK || lsize == 0) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "localization translate failed");
    }

    // 2. Config service: register schema, read previous counter (or default 7), increment & write atomically
    const void* raw_cfg = nullptr;
    const std::string cfg_id = ABC_SERVICE_ID("config");
    if (host->query_service(host->host_context, {cfg_id.data(), cfg_id.size()}, 1, &raw_cfg).code != kSTATUS_V1_OK ||
        !raw_cfg) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "config unavailable");
    }
    state->config = static_cast<const ConfigServiceV1*>(raw_cfg);
    static constexpr char kSchemaJson[] =
        R"({"type":"object","properties":{"counter":{"type":"integer"}},"required":["counter"],"additionalProperties":false})";
    const ByteSpanV1 schema_span{reinterpret_cast<const std::uint8_t*>(kSchemaJson), sizeof(kSchemaJson) - 1};
    if (state->config->register_schema(state->config->user, MakeView("sample.settings"), 1,
                                       schema_span, &state->config_schema).code != kSTATUS_V1_OK) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "config register_schema failed");
    }

    int counter = 7;
    std::uint8_t cbuf[256]{};
    std::size_t csize = sizeof(cbuf);
    std::uint32_t stored_ver = 0;
    const auto r_st = state->config->read(
        state->config->user, MakeView("sample.settings"), &stored_ver,
        MutableByteSpanV1{cbuf, sizeof(cbuf)}, &csize);
    if (r_st.code == kSTATUS_V1_OK && csize > 0) {
        const std::string doc(reinterpret_cast<const char*>(cbuf), csize);
        const auto pos = doc.find(':');
        if (pos != std::string::npos) {
            counter = std::stoi(doc.substr(pos + 1));
        }
    }
    ++counter;
    const std::string next_doc = "{\"counter\":" + std::to_string(counter) + "}";
    const ByteSpanV1 doc_span{reinterpret_cast<const std::uint8_t*>(next_doc.data()), next_doc.size()};
    if (state->config->write_atomic(state->config->user, MakeView("sample.settings"), 1, doc_span).code != kSTATUS_V1_OK) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "config write_atomic failed");
    }

    // 3. Profile + JSON services: load packaged profile JSON & release handle
    const void* raw_prof = nullptr;
    const void* raw_json = nullptr;
    const std::string prof_id = ABC_SERVICE_ID("profile");
    const std::string json_id = ABC_SERVICE_ID("json");
    if (host->query_service(host->host_context, {prof_id.data(), prof_id.size()}, 1, &raw_prof).code != kSTATUS_V1_OK ||
        host->query_service(host->host_context, {json_id.data(), json_id.size()}, 1, &raw_json).code != kSTATUS_V1_OK ||
        !raw_prof || !raw_json) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "profile/json unavailable");
    }
    state->profile = static_cast<const ProfileServiceV1*>(raw_prof);
    state->json = static_cast<const JsonServiceV1*>(raw_json);
    GenerationHandleV1 prof_doc{};
    if (state->profile->load(state->profile->user, MakeView("compatibility.profile.json"), &prof_doc).code != kSTATUS_V1_OK ||
        prof_doc.id == 0) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "profile load failed");
    }
    static_cast<void>(state->json->release(state->json->user, prof_doc));

    // 4. IPC service: register a callable endpoint
    const void* raw_ipc = nullptr;
    const std::string ipc_id = ABC_SERVICE_ID("ipc");
    if (host->query_service(host->host_context, {ipc_id.data(), ipc_id.size()}, 1, &raw_ipc).code != kSTATUS_V1_OK ||
        !raw_ipc) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "ipc unavailable");
    }
    state->ipc = static_cast<const IpcServiceV1*>(raw_ipc);
    IpcEndpointDescriptorV1 ep{};
    ep.struct_size = sizeof(ep);
    ep.endpoint_id = MakeView("abcframework.sample-plugin.ping");
    ep.major_version = 1;
    ep.minor_version = 0;
    ep.request_schema.bytes[0] = 0x01;
    ep.response_schema.bytes[0] = 0x01;
    ep.modes = kIPC_MODE_V1_SYNC_REQUEST;
    ep.affinity = kIPC_AFFINITY_V1_CALLER;
    ep.timeout_milliseconds = 1000;
    ep.reentrancy = kIPC_REENTRANCY_V1_REJECT;
    ep.maximum_request_bytes = 256;
    ep.maximum_response_bytes = 256;
    ep.maximum_event_bytes = 256;
    ep.maximum_queue_depth = 8;
    if (state->ipc->register_endpoint(state->ipc->user, &ep, &OnIpcPing, state, &state->ipc_endpoint).code != kSTATUS_V1_OK ||
        state->ipc_endpoint.id == 0) {
        delete state;
        return MakeStatus(kSTATUS_V1_FAILED, "ipc register failed");
    }

    *plugin_context = state;
    return MakeStatus(kSTATUS_V1_OK);
}

StatusV1 ABC_CALL OnStart(void* plugin_context) {
    auto* state = static_cast<SamplePluginState*>(plugin_context);
    if (!state) return MakeStatus(kSTATUS_V1_INVALID_ARGUMENT, "null state");
    state->started = true;
    return MakeStatus(kSTATUS_V1_OK);
}

void ABC_CALL OnUpdate(void* plugin_context, double /*dt*/) {
    if (auto* state = static_cast<SamplePluginState*>(plugin_context)) {
        ++state->updates;
    }
}

StatusV1 ABC_CALL OnStop(void* plugin_context, std::uint32_t /*deadline_ms*/) {
    if (auto* state = static_cast<SamplePluginState*>(plugin_context)) {
        state->started = false;
    }
    return MakeStatus(kSTATUS_V1_OK);
}

void ABC_CALL OnUnload(void* plugin_context) {
    delete static_cast<SamplePluginState*>(plugin_context);
}

}  // namespace

extern "C" __declspec(dllexport)
abc::abi::StatusV1 ABC_CALL ABC_BRAND_SYMBOL(PluginEntryV1)(abc::abi::PluginDescriptorV1* descriptor) {
    using namespace abc::abi;
    if (!descriptor || descriptor->struct_size < sizeof(PluginDescriptorV1)) {
        return MakeStatus(kSTATUS_V1_INVALID_ARGUMENT, "invalid descriptor");
    }
    descriptor->api_major = 1;
    descriptor->api_minor = 0;
    descriptor->id = MakeView("abcframework.sample-plugin");
    descriptor->name = MakeView("Sample Integration Plugin");
    descriptor->author = MakeView("ABCFramework");
    descriptor->version = MakeView("1.0.0");
    descriptor->on_load = &OnLoad;
    descriptor->on_start = &OnStart;
    descriptor->on_stop = &OnStop;
    descriptor->on_unload = &OnUnload;
    descriptor->on_update = &OnUpdate;
    descriptor->on_draw = nullptr;
    return MakeStatus(kSTATUS_V1_OK);
}
