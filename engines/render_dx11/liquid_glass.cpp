#include <abc/liquid_glass.hpp>
#include <abc/render_glass_internal.hpp>
#include <backends/imgui_impl_dx11.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <memory>
ABC_NAMESPACE_BEGIN
namespace glass {
namespace {
using Microsoft::WRL::ComPtr;
using namespace detail;
struct RenderTarget final {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> view;
    ComPtr<ID3D11ShaderResourceView> resource;
    UINT width{};
    UINT height{};
};

struct Renderer final {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> full_screen;
    ComPtr<ID3D11VertexShader> quad;
    ComPtr<ID3D11PixelShader> downsample;
    ComPtr<ID3D11PixelShader> blur;
    ComPtr<ID3D11PixelShader> glass;
    ComPtr<ID3D11Buffer> glass_constants;
    ComPtr<ID3D11Buffer> pass_constants;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11BlendState> opaque;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> pass_rasterizer;
    ComPtr<ID3D11DepthStencilState> depth_off;
    ComPtr<ID3D11Texture2D> backdrop;
    ComPtr<ID3D11ShaderResourceView> backdrop_view;
    UINT backdrop_width{};
    UINT backdrop_height{};
    DXGI_FORMAT backdrop_format{DXGI_FORMAT_UNKNOWN};
    RenderTarget half;
    RenderTarget half_scratch;
    RenderTarget quarter;
    RenderTarget scratch;
    int captured_frame{-1};
    std::array<ComPtr<ID3D11Texture2D>, 4> desktop_layer;
    std::array<ComPtr<ID3D11ShaderResourceView>, 3> desktop_views;
    bool desktop_sharp{};
    bool desktop_blur{};
};

std::unique_ptr<Renderer> g_renderer;
bool CreateTarget(ID3D11Device* device, RenderTarget& target,
    const UINT width, const UINT height) noexcept {
    if (target.texture != nullptr && target.width == width && target.height == height) {
        return true;
    }
    target = {};
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&description, nullptr, &target.texture)) ||
        FAILED(device->CreateRenderTargetView(target.texture.Get(), nullptr, &target.view)) ||
        FAILED(device->CreateShaderResourceView(
            target.texture.Get(), nullptr, &target.resource))) {
        target = {};
        return false;
    }
    target.width = width;
    target.height = height;
    return true;
}

bool EnsureTargets(Renderer& renderer, const D3D11_TEXTURE2D_DESC& source) noexcept {
    if (renderer.backdrop == nullptr || renderer.backdrop_width != source.Width ||
        renderer.backdrop_height != source.Height ||
        renderer.backdrop_format != source.Format) {
        renderer.backdrop.Reset();
        renderer.backdrop_view.Reset();
        D3D11_TEXTURE2D_DESC description{};
        description.Width = source.Width;
        description.Height = source.Height;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = source.Format;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(renderer.device->CreateTexture2D(
                &description, nullptr, &renderer.backdrop)) ||
            FAILED(renderer.device->CreateShaderResourceView(
                renderer.backdrop.Get(), nullptr, &renderer.backdrop_view))) {
            renderer.backdrop.Reset();
            renderer.backdrop_view.Reset();
            return false;
        }
        renderer.backdrop_width = source.Width;
        renderer.backdrop_height = source.Height;
        renderer.backdrop_format = source.Format;
    }
    const UINT half_width = (std::max)(1U, (source.Width + 1U) / 2U);
    const UINT half_height = (std::max)(1U, (source.Height + 1U) / 2U);
    const UINT quarter_width = (std::max)(1U, (source.Width + 3U) / 4U);
    const UINT quarter_height = (std::max)(1U, (source.Height + 3U) / 4U);
    return CreateTarget(renderer.device.Get(), renderer.half, half_width, half_height) &&
        CreateTarget(renderer.device.Get(), renderer.half_scratch, half_width, half_height) &&
        CreateTarget(renderer.device.Get(), renderer.quarter, quarter_width, quarter_height) &&
        CreateTarget(renderer.device.Get(), renderer.scratch, quarter_width, quarter_height);
}

template <typename T>
void Upload(ID3D11DeviceContext* context, ID3D11Buffer* buffer, const T& value) noexcept {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &value, sizeof(T));
        context->Unmap(buffer, 0);
    }
}

void CaptureCallback(const ImDrawList*, const ImDrawCmd* draw_command) {
    const auto* command = static_cast<const Command*>(draw_command->UserCallbackData);
    if (command == nullptr) return;
    Renderer* const renderer = g_renderer.get();
    if (renderer == nullptr) return;
    ID3D11DeviceContext* const context = renderer->context.Get();
    ComPtr<ID3D11RenderTargetView> output;
    ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(1, &output, &depth);
    if (output == nullptr) return;
    ComPtr<ID3D11Resource> resource;
    output->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (resource == nullptr || FAILED(resource.As(&texture))) return;
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    if (description.SampleDesc.Count != 1 || !EnsureTargets(*renderer, description)) return;

    const CapturePlan plan = PlanCapture(*command, {description.Width, description.Height},
        {renderer->half.width, renderer->half.height}, {renderer->quarter.width, renderer->quarter.height});
    if (!HasPixels(plan.copy)) return;
    ID3D11ShaderResourceView* const unbound[3]{};
    context->PSSetShaderResources(0, 3, unbound);
    const RECT& r = plan.copy;
    if (r.left == 0 && r.top == 0 && r.right == static_cast<LONG>(description.Width) &&
        r.bottom == static_cast<LONG>(description.Height)) {
        context->CopyResource(renderer->backdrop.Get(), texture.Get());
    } else {
        const D3D11_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0,
            static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
        context->CopySubresourceRegion(renderer->backdrop.Get(), 0, box.left, box.top, 0, texture.Get(), 0, &box);
    }
    renderer->desktop_sharp = false;
    if (!command->blur) {
        renderer->captured_frame = command->frame;
        return;
    }

    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(renderer->full_screen.Get(), nullptr, 0);
    context->PSSetSamplers(0, 1, renderer->sampler.GetAddressOf());
    const float blend_factor[4]{};
    context->OMSetBlendState(renderer->opaque.Get(), blend_factor, 0xffffffffU);
    context->OMSetDepthStencilState(renderer->depth_off.Get(), 0);
    context->RSSetState(renderer->pass_rasterizer.Get());
    context->PSSetConstantBuffers(0, 1, renderer->pass_constants.GetAddressOf());
    const RenderTarget* const levels[LevelCount]{nullptr, &renderer->half, &renderer->half_scratch,
        &renderer->quarter, &renderer->scratch};
    UINT viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    context->RSGetViewports(&viewport_count, viewports.data());
    for (std::size_t i = 0; i < plan.count; ++i) {
        if (!HasPixels(plan.passes[i])) continue;
        const BlurPass& pass = kBlurPasses[i];
        const RenderTarget* source = levels[pass.source];
        const RenderTarget& target = *levels[pass.target];
        ID3D11ShaderResourceView* srv = source ? source->resource.Get() : renderer->backdrop_view.Get();
        context->PSSetShaderResources(0, 3, unbound);
        context->OMSetRenderTargets(1, target.view.GetAddressOf(), nullptr);
        const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(target.width),
            static_cast<float>(target.height), 0.0f, 1.0f};
        context->RSSetViewports(1, &viewport);
        PassConstants constants;
        constants.texel[0] = 1.0f / static_cast<float>(source ? source->width : description.Width);
        constants.texel[1] = 1.0f / static_cast<float>(source ? source->height : description.Height);
        constants.texel[2] = pass.dx;
        constants.texel[3] = pass.dy;
        constants.pass[0] = pass.spread;
        Upload(context, renderer->pass_constants.Get(), constants);
        context->PSSetShader(pass.spread ? renderer->blur.Get() : renderer->downsample.Get(), nullptr, 0);
        context->PSSetShaderResources(0, 1, &srv);
        context->RSSetScissorRects(1, &plan.passes[i]);
        context->Draw(3, 0);
    }
    context->PSSetShaderResources(0, 3, unbound);
    context->OMSetRenderTargets(1, output.GetAddressOf(), depth.Get());
    context->RSSetViewports(viewport_count, viewports.data());
    renderer->captured_frame = command->frame;
    renderer->desktop_blur = false;
}

void SurfaceCallback(const ImDrawList*, const ImDrawCmd* draw_command) {
    const auto* const recorded = static_cast<const Command*>(draw_command->UserCallbackData);
    if (recorded == nullptr) return;
    Renderer* const renderer = g_renderer.get();
    const Command* const command = recorded;
    if (renderer == nullptr) return;
    ID3D11DeviceContext* const context = renderer->context.Get();
    UINT viewport_count = 1;
    D3D11_VIEWPORT viewport{};
    context->RSGetViewports(&viewport_count, &viewport);
    if (viewport_count == 0 || viewport.Width <= 0.0f || viewport.Height <= 0.0f) return;
    GlassConstants constants = command->constants;
    constants.screen[0] = viewport.Width;
    constants.screen[1] = viewport.Height;
    constants.screen[2] = 1.0f / viewport.Width;
    constants.screen[3] = 1.0f / viewport.Height;
    const bool backdrop_ready = renderer->captured_frame == command->frame &&
        renderer->backdrop_view != nullptr &&
        static_cast<float>(renderer->backdrop_width) == viewport.Width &&
        static_cast<float>(renderer->backdrop_height) == viewport.Height;
    if (!backdrop_ready) {
        // Nothing was captured for this frame: draw the tint alone rather than
        // refracting a stale picture.
        constants.tint[3] = 1.0f;
        constants.light[3] = 1.0f;
    }
    Upload(context, renderer->glass_constants.Get(), constants);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(renderer->quad.Get(), nullptr, 0);
    context->PSSetShader(renderer->glass.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, renderer->glass_constants.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, renderer->glass_constants.GetAddressOf());
    ID3D11ShaderResourceView* resources[3]{};
    if (backdrop_ready) {
        resources[0] = renderer->desktop_sharp ? renderer->desktop_views[0].Get() : renderer->backdrop_view.Get();
        resources[1] = renderer->desktop_blur ? renderer->desktop_views[2].Get() : renderer->quarter.resource.Get();
        resources[2] = renderer->desktop_blur ? renderer->desktop_views[1].Get() : renderer->half.resource.Get();
    }
    context->PSSetShaderResources(0, 3, resources);
    context->PSSetSamplers(0, 1, renderer->sampler.GetAddressOf());
    const float blend_factor[4]{};
    context->OMSetBlendState(renderer->blend.Get(), blend_factor, 0xffffffffU);
    D3D11_RECT scissor{0, 0, static_cast<LONG>(viewport.Width),
        static_cast<LONG>(viewport.Height)};
    if (command->clip) {
        scissor.left = (std::max)(0L, static_cast<LONG>(draw_command->ClipRect.x));
        scissor.top = (std::max)(0L, static_cast<LONG>(draw_command->ClipRect.y));
        scissor.right = (std::min)(scissor.right, static_cast<LONG>(draw_command->ClipRect.z));
        scissor.bottom = (std::min)(scissor.bottom, static_cast<LONG>(draw_command->ClipRect.w));
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) return;
    }
    context->RSSetScissorRects(1, &scissor);
    context->Draw(4, 0);
    ID3D11ShaderResourceView* const unbound[3]{};
    context->PSSetShaderResources(0, 3, unbound);
}


// ---------------------------------------------------------------------------
} // namespace
bool InitializeRenderer(ID3D11Device* device, ID3D11DeviceContext* context,
    const bool palette_tint) noexcept {
    ShutdownRenderer();
    if (device == nullptr || context == nullptr) return false;
    try {
        auto renderer = std::make_unique<Renderer>();
        renderer->device = device;
        renderer->context = context;
        detail::SetRendererPaletteTint(palette_tint);
        if (FAILED(device->CreateVertexShader(detail::full_screen_vs.data(), detail::full_screen_vs.size(),
                nullptr, &renderer->full_screen)) ||
            FAILED(device->CreateVertexShader(detail::surface_vs.data(), detail::surface_vs.size(),
                nullptr, &renderer->quad)) ||
            FAILED(device->CreatePixelShader(detail::downsample_ps.data(), detail::downsample_ps.size(),
                nullptr, &renderer->downsample)) ||
            FAILED(device->CreatePixelShader(detail::blur_ps.data(), detail::blur_ps.size(),
                nullptr, &renderer->blur)) ||
            FAILED(device->CreatePixelShader(detail::surface_ps.data(), detail::surface_ps.size(),
                nullptr, &renderer->glass))) {
            return false;
        }
        D3D11_BUFFER_DESC buffer{};
        buffer.Usage = D3D11_USAGE_DYNAMIC;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        buffer.ByteWidth = sizeof(GlassConstants);
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &renderer->glass_constants))) return false;
        buffer.ByteWidth = sizeof(PassConstants);
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &renderer->pass_constants))) return false;

        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&sampler, &renderer->sampler))) return false;

        D3D11_BLEND_DESC blend{};
        blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&blend, &renderer->opaque))) return false;
        blend.RenderTarget[0].BlendEnable = TRUE;
        blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        if (FAILED(device->CreateBlendState(&blend, &renderer->blend))) return false;

        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        raster.ScissorEnable = TRUE;
        if (FAILED(device->CreateRasterizerState(&raster, &renderer->pass_rasterizer))) return false;

        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = FALSE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if (FAILED(device->CreateDepthStencilState(&depth, &renderer->depth_off))) return false;
        g_renderer = std::move(renderer);
        detail::InstallRendererBackend({CaptureCallback, SurfaceCallback,
            []() noexcept { g_renderer.reset(); }}, palette_tint);
        return true;
    } catch (...) {
        return false;
    }
}

void RenderDrawData(ID3D11DeviceContext* context, ImDrawData* data,
    ID3D11RenderTargetView* target) noexcept {
    if (context == nullptr || data == nullptr) return;
    // A hidden UI has no lists to submit. Leave the game's pipeline untouched;
    // callback-only lists still need submission even when they have no vertices.
    if (data->CmdListsCount == 0 ||
        data->DisplaySize.x <= 0.0f || data->DisplaySize.y <= 0.0f) return;
    // Only the ImGui and glass shaders are known to write PS slots 0..2
    // exclusively. An external callback may also populate previously null
    // slots, in which case the entire input table must be restored.
    const auto known_callbacks = [&] {
        for (const ImDrawList* list : data->CmdLists) {
            for (const ImDrawCmd& draw : list->CmdBuffer) {
                const auto fn = draw.UserCallback;
                if (fn && fn != ImDrawCallback_ResetRenderState &&
                    fn != CaptureCallback && fn != SurfaceCallback) return false;
            }
        }
        return true;
    };
    // Save once per submission, rather than issuing COM queries for every
    // card. Preserve outputs before binding the overlay: DX11 automatically
    // clears any SRV of the same texture when it becomes a render target.
    struct MaterialBindings final {
        enum : UINT { kResources = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, kUavs = 64 }; // D3D11.1; feature level 11.0 uses eight.
        ID3D11DeviceContext* context;
        ID3D11Buffer* constants{};
        ID3D11HullShader* hull{};
        ID3D11DomainShader* domain{};
        ID3D11ComputeShader* compute{};
        ID3D11ClassInstance* instances[3][D3D11_SHADER_MAX_INTERFACES]{};
        UINT instance_counts[3]{D3D11_SHADER_MAX_INTERFACES,
            D3D11_SHADER_MAX_INTERFACES, D3D11_SHADER_MAX_INTERFACES};
        ID3D11ShaderResourceView* resources[6][kResources]{};
        UINT restore_counts[6]{3};
        ID3D11RenderTargetView* outputs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* depth{};
        ID3D11UnorderedAccessView* output_uavs[kUavs]{};
        ID3D11UnorderedAccessView* compute_uavs[kUavs]{};
        UINT output_count{};
        UINT uav_count{};
        bool full_inputs{};

        MaterialBindings(ID3D11DeviceContext* value, bool bind_target, bool trim) noexcept
            : context(value), full_inputs(bind_target) {
            // ImGui's DX11 backend clears HS/DS/CS during setup but only
            // backs up VS/PS/GS. Preserve dynamic-linkage instances as well.
            context->HSGetShader(&hull, instances[0], &instance_counts[0]);
            context->DSGetShader(&domain, instances[1], &instance_counts[1]);
            context->CSGetShader(&compute, instances[2], &instance_counts[2]);
            context->PSGetConstantBuffers(0, 1, &constants);
            context->PSGetShaderResources(0, full_inputs ? kResources : 3, resources[0]);
            if (full_inputs) {
                context->VSGetShaderResources(0, kResources, resources[1]);
                context->GSGetShaderResources(0, kResources, resources[2]);
                context->HSGetShaderResources(0, kResources, resources[3]);
                context->DSGetShaderResources(0, kResources, resources[4]);
                context->CSGetShaderResources(0, kResources, resources[5]);
                // OMSetRenderTargets can null an alias at any slot. Keep
                // every non-null input, even one at the end of a sparse table.
                for (UINT stage = 0; stage < std::size(resources); ++stage) {
                    UINT count = kResources;
                    if (trim) {
                        while (count > restore_counts[stage] && !resources[stage][count - 1]) --count;
                    }
                    restore_counts[stage] = count;
                }
            }
            context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT,
                outputs, &depth);
            for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                if (outputs[i] != nullptr) output_count = i + 1;
            }
            ID3D11Device* device{};
            context->GetDevice(&device);
            const auto level = device->GetFeatureLevel();
            device->Release();
            uav_count = level >= D3D_FEATURE_LEVEL_11_1 ? kUavs :
                level >= D3D_FEATURE_LEVEL_11_0 ? D3D11_PS_CS_UAV_REGISTER_COUNT : 0;
            if (uav_count != 0) {
                context->OMGetRenderTargetsAndUnorderedAccessViews(
                    0, nullptr, nullptr, 0, uav_count, output_uavs);
                context->CSGetUnorderedAccessViews(0, uav_count, compute_uavs);
            }
        }
        ~MaterialBindings() {
            // Bind original outputs together before inputs. Preserve UAV
            // append/consume counters, and use the actual RTV count: binding
            // eight slots (even null ones) would silently clear pixel UAVs.
            UINT counters[kUavs];
            std::fill(std::begin(counters), std::end(counters), UINT(-1));
            if (uav_count != 0) {
                if (output_count < uav_count) {
                    context->OMSetRenderTargetsAndUnorderedAccessViews(output_count,
                        outputs, depth, output_count, uav_count - output_count,
                        output_uavs + output_count, counters);
                } else {
                    context->OMSetRenderTargets(output_count, outputs, depth);
                }
                context->CSSetUnorderedAccessViews(0, uav_count, compute_uavs, counters);
            } else {
                context->OMSetRenderTargets(output_count, outputs, depth);
            }
            context->HSSetShader(hull, instances[0], instance_counts[0]);
            context->DSSetShader(domain, instances[1], instance_counts[1]);
            context->CSSetShader(compute, instances[2], instance_counts[2]);
            context->PSSetConstantBuffers(0, 1, &constants);
            context->PSSetShaderResources(0, restore_counts[0], resources[0]);
            if (restore_counts[1]) context->VSSetShaderResources(0, restore_counts[1], resources[1]);
            if (restore_counts[2]) context->GSSetShaderResources(0, restore_counts[2], resources[2]);
            if (restore_counts[3]) context->HSSetShaderResources(0, restore_counts[3], resources[3]);
            if (restore_counts[4]) context->DSSetShaderResources(0, restore_counts[4], resources[4]);
            if (restore_counts[5]) context->CSSetShaderResources(0, restore_counts[5], resources[5]);
            if (hull != nullptr) hull->Release();
            if (domain != nullptr) domain->Release();
            if (compute != nullptr) compute->Release();
            for (auto& stage : instances)
                for (auto* instance : stage) if (instance != nullptr) instance->Release();
            if (constants != nullptr) constants->Release();
            for (UINT stage = 0; stage < std::size(resources); ++stage)
                for (UINT i = 0; i < restore_counts[stage]; ++i)
                    if (resources[stage][i]) resources[stage][i]->Release();
            for (auto* output : outputs) if (output != nullptr) output->Release();
            for (auto* uav : output_uavs) if (uav != nullptr) uav->Release();
            for (auto* uav : compute_uavs) if (uav != nullptr) uav->Release();
            if (depth != nullptr) depth->Release();
        }
    } bindings(context, target != nullptr, target && known_callbacks());
    if (target != nullptr) context->OMSetRenderTargets(1, &target, nullptr);
    try {
        ImGui_ImplDX11_RenderDrawData(data);
    } catch (...) {
        // A draw-list callback must not unwind into the game's Present chain.
    }
}

bool SaveDesktopLayer(ID3D11RenderTargetView* target) noexcept {
    Renderer* const renderer = g_renderer.get();
    if (!renderer || !target || renderer->captured_frame != ImGui::GetFrameCount()) return false;
    ComPtr<ID3D11Resource> color;
    target->GetResource(&color);
    const std::array<ID3D11Resource*, 4> inputs{
        color.Get(), renderer->backdrop.Get(), renderer->half.texture.Get(), renderer->quarter.texture.Get()};
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        D3D11_TEXTURE2D_DESC desc{};
        static_cast<ID3D11Texture2D*>(inputs[i])->GetDesc(&desc);
        auto& saved = renderer->desktop_layer[i];
        D3D11_TEXTURE2D_DESC previous{};
        if (saved) saved->GetDesc(&previous);
        if (previous.Width != desc.Width || previous.Height != desc.Height || previous.Format != desc.Format) {
            desc.BindFlags = i == 0 ? 0 : D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = 0;
            saved.Reset();
            if (FAILED(renderer->device->CreateTexture2D(&desc, nullptr, &saved))) return false;
            if (i != 0 && FAILED(renderer->device->CreateShaderResourceView(
                    saved.Get(), nullptr, renderer->desktop_views[i - 1].ReleaseAndGetAddressOf()))) {
                saved.Reset();
                return false;
            }
        }
        renderer->context->CopyResource(saved.Get(), inputs[i]);
    }
    return true;
}

void RestoreDesktopLayer(ID3D11RenderTargetView* target, const RECT& area) noexcept {
    Renderer& renderer = *g_renderer;
    ComPtr<ID3D11Resource> color;
    target->GetResource(&color);
    const D3D11_BOX box{static_cast<UINT>(area.left), static_cast<UINT>(area.top), 0,
        static_cast<UINT>(area.right), static_cast<UINT>(area.bottom), 1};
    renderer.context->CopySubresourceRegion(color.Get(), 0, box.left, box.top, 0,
        renderer.desktop_layer[0].Get(), 0, &box);
    renderer.desktop_sharp = true;
    renderer.desktop_blur = true;
    renderer.captured_frame = ImGui::GetFrameCount();
}
}
ABC_NAMESPACE_END
