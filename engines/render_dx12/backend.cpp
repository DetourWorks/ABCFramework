#include <abc/render/dx12/backend.hpp>
#include <abc/liquid_glass.hpp>
#include <abc/thread_local_value.hpp>
#include <backends/imgui_impl_dx12.h>
#include <imgui.h>
#include <algorithm>
#include <iomanip>
#include <sstream>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render::dx12 {
namespace {
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using BarrierFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,ID3D12CommandAllocator*,ID3D12PipelineState*);
using CreateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*,IUnknown*,DXGI_SWAP_CHAIN_DESC*,IDXGISwapChain**);
using CreateHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*,IUnknown*,HWND,const DXGI_SWAP_CHAIN_DESC1*,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,IDXGIOutput*,IDXGISwapChain1**);
using CreateCoreFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*,IUnknown*,IUnknown*,const DXGI_SWAP_CHAIN_DESC1*,IDXGIOutput*,IDXGISwapChain1**);
ExecuteFn execute_original{};
BarrierFn barrier_original{};
ResetFn reset_original{};
CreateFn create_original{};
CreateHwndFn create_hwnd_original{};
CreateCoreFn create_core_original{};
std::uint64_t execute_id{},barrier_id{},reset_id{},create_id{},create_hwnd_id{},create_core_id{};
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
using EnhancedFn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*,UINT32,const D3D12_BARRIER_GROUP*);
EnhancedFn enhanced_original{};
std::uint64_t enhanced_id{};
#endif
ThreadLocalScalar<bool> auxiliary_active;
struct AuxiliaryGuard {
    bool previous{auxiliary_active.Get()};
    AuxiliaryGuard(){auxiliary_active.Set(true);}
    ~AuxiliaryGuard(){auxiliary_active.Set(previous);}
};

void STDMETHODCALLTYPE HookBarrier(ID3D12GraphicsCommandList* list,UINT count,const D3D12_RESOURCE_BARRIER* barriers){
    auto lease=AcquireRendererHookLease(barrier_id);
    barrier_original(list,count,barriers);
    if(!lease||InPresentCallback()||auxiliary_active.Get())return;
    if(auto* state=g_state.load(std::memory_order_acquire))if(auto channel=GetState(*state).frame_aux)channel->Observe(list,count,barriers);
}
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
void STDMETHODCALLTYPE HookEnhanced(ID3D12GraphicsCommandList7* list,UINT32 count,const D3D12_BARRIER_GROUP* groups){
    auto lease=AcquireRendererHookLease(enhanced_id);
    enhanced_original(list,count,groups);
    if(!lease||InPresentCallback()||auxiliary_active.Get())return;
    if(auto* state=g_state.load(std::memory_order_acquire))if(auto channel=GetState(*state).frame_aux)channel->ObserveEnhanced(list,count,groups);
}
#endif
HRESULT STDMETHODCALLTYPE HookReset(ID3D12GraphicsCommandList* list,ID3D12CommandAllocator* allocator,ID3D12PipelineState* pipeline){
    auto lease=AcquireRendererHookLease(reset_id);
    const auto result=reset_original(list,allocator,pipeline);
    if(lease&&SUCCEEDED(result)&&!auxiliary_active.Get())if(auto* state=g_state.load(std::memory_order_acquire))if(auto channel=GetState(*state).frame_aux)channel->ResetList(list);
    return result;
}
void STDMETHODCALLTYPE HookExecute(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists){
    const auto lease_started=std::chrono::steady_clock::now();
    auto lease=AcquireRendererHookLease(execute_id);
    auto* state=lease?g_state.load(std::memory_order_acquire):nullptr;
    if(!state||auxiliary_active.Get()){execute_original(queue,count,lists);return;}
    const bool sampled=state->performance.Enabled();
    if(sampled)state->performance.ObserveExecute();
    const auto capture_started=std::chrono::steady_clock::now();
    CaptureCommandQueue(*state,queue);
    const auto original_started=std::chrono::steady_clock::now();
    AuxiliaryGuard guard;
    auto channel=GetState(*state).frame_aux;
    std::uintptr_t presented_buffer{};
    const bool outside=!InPresentCallback();
    if(channel)channel->Execute(queue,count,lists,execute_original,outside,&presented_buffer);
    else execute_original(queue,count,lists);
    if(sampled){
        state->performance.Record(EmbeddedPerformanceStage::ExecuteLease,capture_started-lease_started);
        state->performance.Record(EmbeddedPerformanceStage::ExecuteCapture,original_started-capture_started);
        state->performance.Record(EmbeddedPerformanceStage::ExecuteOriginal,std::chrono::steady_clock::now()-original_started);
    }
    if(!channel||!outside||state->render_api!=EmbeddedRenderApi::D3D12)return;
    const bool probe=!presented_buffer&&GetState(*state).present_thread.load(std::memory_order_relaxed)==GetCurrentThreadId()&&
        GetTickCount64()>=GetState(*state).next_buffer_probe_ms.load(std::memory_order_relaxed)&&queue->GetDesc().Type==D3D12_COMMAND_LIST_TYPE_DIRECT;
    if(presented_buffer||probe)state->backend->Render(*state,nullptr,0,queue,presented_buffer);
}
HRESULT STDMETHODCALLTYPE HookCreate(IDXGIFactory* factory,IUnknown* device,DXGI_SWAP_CHAIN_DESC* desc,IDXGISwapChain** chain){
    auto lease=AcquireRendererHookLease(create_id);const auto result=create_original(factory,device,desc,chain);
    if(lease&&SUCCEEDED(result)&&chain)BindPresentationQueue(*chain,device);return result;
}
HRESULT STDMETHODCALLTYPE HookCreateHwnd(IDXGIFactory2* factory,IUnknown* device,HWND window,const DXGI_SWAP_CHAIN_DESC1* desc,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,IDXGIOutput* output,IDXGISwapChain1** chain){
    auto lease=AcquireRendererHookLease(create_hwnd_id);const auto result=create_hwnd_original(factory,device,window,desc,fullscreen,output,chain);
    if(lease&&SUCCEEDED(result)&&chain)BindPresentationQueue(*chain,device);return result;
}
HRESULT STDMETHODCALLTYPE HookCreateCore(IDXGIFactory2* factory,IUnknown* device,IUnknown* window,const DXGI_SWAP_CHAIN_DESC1* desc,IDXGIOutput* output,IDXGISwapChain1** chain){
    auto lease=AcquireRendererHookLease(create_core_id);const auto result=create_core_original(factory,device,window,desc,output,chain);
    if(lease&&SUCCEEDED(result)&&chain)BindPresentationQueue(*chain,device);return result;
}
std::uint64_t SwapChainArea(IDXGISwapChain* chain){
    DXGI_SWAP_CHAIN_DESC desc{};RECT rect{};
    if(!chain||FAILED(chain->GetDesc(&desc))||!desc.OutputWindow||!GetClientRect(desc.OutputWindow,&rect))return 0;
    return static_cast<std::uint64_t>((std::max)(0L,rect.right-rect.left))*static_cast<std::uint64_t>((std::max)(0L,rect.bottom-rect.top));
}
class Renderer final:public IEmbeddedRenderer {
public:
    explicit Renderer(RendererOptions options):options_(std::move(options)){
        native_.frame_aux=options_.auxiliary;
        native_.preserve_queue_on_plain_resize=options_.preserve_queue_on_plain_resize;
    }
    void* Data(EmbeddedRenderApi api)noexcept override{return api==EmbeddedRenderApi::D3D12?&native_:nullptr;}
    void AppendRenderEventFields(LogDetails& details)const override{
        details.fields.push_back({"buffer_epoch",std::to_string(native_.back_buffer_epoch)});
    }
    bool InstallHooks(EmbeddedState& state)override{
        if(native_.frame_aux)native_.frame_aux->Prepare();
        const auto targets=DiscoverHookTargets(state.identity);if(!targets)return false;
        native_.execute_target=targets.execute_command_lists;
        const auto install=[&](void* target,void* detour,std::string_view label,void** original,std::uint64_t* id){
            return target&&InstallEmbeddedHook(state,target,detour,label,original,id);
        };
        bool installed=true;
        if(native_.frame_aux){
            installed=install(targets.resource_barrier,reinterpret_cast<void*>(HookBarrier),"resource-barrier",reinterpret_cast<void**>(&barrier_original),&barrier_id)&&
                install(targets.reset_command_list,reinterpret_cast<void*>(HookReset),"reset-command-list",reinterpret_cast<void**>(&reset_original),&reset_id);
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
            if(installed&&targets.enhanced_barrier)installed=install(targets.enhanced_barrier,reinterpret_cast<void*>(HookEnhanced),"enhanced-barrier",reinterpret_cast<void**>(&enhanced_original),&enhanced_id);
#endif
        }
        installed=installed&&install(targets.create_swap_chain,reinterpret_cast<void*>(HookCreate),"create-swap-chain",reinterpret_cast<void**>(&create_original),&create_id)&&
            install(targets.create_swap_chain_for_hwnd,reinterpret_cast<void*>(HookCreateHwnd),"create-swap-chain-hwnd",reinterpret_cast<void**>(&create_hwnd_original),&create_hwnd_id)&&
            install(targets.create_swap_chain_for_core_window,reinterpret_cast<void*>(HookCreateCore),"create-swap-chain-core-window",reinterpret_cast<void**>(&create_core_original),&create_core_id)&&
            install(targets.execute_command_lists,reinterpret_cast<void*>(HookExecute),"execute-command-lists",reinterpret_cast<void**>(&execute_original),&execute_id);
        if(installed&&InstallSwapChainHookSet(state,targets)==EmbeddedHookInstallResult::Installed)return true;
        static_cast<void>(RemoveEmbeddedHooks(state,std::chrono::seconds(5)));return false;
    }
    void WorkerTick(EmbeddedState&)override{
        if(native_.frame_aux&&options_.auxiliary_key){
            // Match the original host's refresh interval without slowing other worker tasks.
            const auto tick = std::chrono::steady_clock::now();
            if (tick < next_auxiliary_refresh_) return;
            next_auxiliary_refresh_ = tick + std::chrono::milliseconds(250);
            const auto now=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            native_.frame_aux->UpdateKey(options_.auxiliary_key(),now);
        }
    }
    void ReleaseHookResources(EmbeddedState&)noexcept override{
        {
            std::scoped_lock lock(native_.queue_mutex);
            native_.queue_capture.Clear();
        }
        execute_original=nullptr;barrier_original=nullptr;reset_original=nullptr;create_original=nullptr;create_hwnd_original=nullptr;create_core_original=nullptr;
        native_.execute_target=nullptr;
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
        enhanced_original=nullptr;
#endif
    }
    bool IsCurrentSource(IDXGISwapChain* chain) const noexcept override {
        return SameComObject(native_.source_swap_chain, chain);
    }
    void Render(EmbeddedState& state,IDXGISwapChain* chain,UINT flags,void* submission,std::uintptr_t presented_buffer)override{
        if(flags&DXGI_PRESENT_TEST)return;
        const bool sampled=state.performance.SampleRender();
        PerformanceTimer total(state.performance,EmbeddedPerformanceStage::RenderTotal,sampled);
        {
            const auto lock_started=std::chrono::steady_clock::now();
            std::unique_lock lock(state.render_mutex,std::defer_lock);std::optional<UINT> submission_present;
            if(submission){if(!options_.render_on_submission)return;submission_present=TryLockSubmission(state,lock,presented_buffer);if(!submission_present)return;chain=native_.source_swap_chain;}
            else if(!lock.try_lock())return;
            if(sampled)state.performance.Record(EmbeddedPerformanceStage::RenderLockWait,std::chrono::steady_clock::now()-lock_started);
            if(state.graphics_retirement_requested.load(std::memory_order_acquire))return;
            PerformanceTimer setup(state.performance,EmbeddedPerformanceStage::RenderSetup,sampled);
            const auto lifecycle=state.renderer.load();
            if(lifecycle==RendererLifecycle::ResizePending||lifecycle==RendererLifecycle::Stopping||lifecycle==RendererLifecycle::Stopped)return;
            if(render::HasRenderer(lifecycle)&&!SameComObject(native_.source_swap_chain,chain)){
                if(state.window&&IsWindow(state.window)&&IsWindowVisible(state.window)&&SwapChainArea(chain)<=state.selected_area+state.selected_area/4)return;
                if(!ReleaseGraphics(state,RendererLifecycle::Cold,false))return;
            }
            if(!render::HasRenderer(state.renderer.load())){
                if (state.preparing_fonts.load(std::memory_order_acquire)) return;
                if(!state.plugins||state.Quarantined()||!state.platform_ui_prepared)return;
                if(state.platform_ui_initialized&&!ReleaseGraphics(state,RendererLifecycle::Cold,false))return;
                state.renderer=RendererLifecycle::Discovering;
                if(!Initialize(state,chain))return;
                if(!CompleteGraphicsInitialization(state,CreateEmbeddedUiResourceRenderBackend(state)))return;
            }
            chain=native_.source_swap_chain;
            if(!submission)state.selected_presents.fetch_add(1,std::memory_order_relaxed);
            Frame frame;
            if(!BeginFrame(state,chain,static_cast<ID3D12CommandQueue*>(submission),presented_buffer,frame,setup,sampled))return;
            const auto ui=DrawHostFrame(state,sampled,frame.capture_generation,frame.probing);
            ImDrawData* draw_data=ui.draw_data;
            const bool replaying = !ui.completed || !ui.draw_data;
            if (replaying) {
                // Resource preparation invalidates completed_ui_frame before
                // changing its textures. A contended plugin gate can still
                // replay that generation, provided it fits the current buffer.
                draw_data=!frame.probing&&!ui.skipped&&
                    state.completed_ui_frame&&ImGui::GetCurrentContext()==state.imgui_context&&
                    !state.graphics_retirement_requested.load(std::memory_order_acquire)
                    ?ImGui::GetDrawData():nullptr;
                const auto target=frame.back_buffer->GetDesc();
                if(!draw_data||draw_data->CmdListsCount==0||
                    draw_data->DisplaySize.x*draw_data->FramebufferScale.x!=target.Width||
                    draw_data->DisplaySize.y*draw_data->FramebufferScale.y!=target.Height){
                    CancelFrame(state,frame);return;
                }
            }
            if(!Submit(state,frame,submission_present,sampled,replaying))return;
            if (replaying) {
                native_.last_ui_replay_fence =
                    (std::max)(native_.last_ui_replay_fence, frame.context->fence_value);
            }
            state.last_ui_vertices.store(draw_data->TotalVtxCount,std::memory_order_relaxed);
            state.submitted_frames.fetch_add(1,std::memory_order_relaxed);
        }
    }
    bool BeforeResize(EmbeddedState& state,IDXGISwapChain* chain,UINT count,IUnknown* const* queues,bool validate)override{
        std::scoped_lock lock(state.render_mutex);const auto lifecycle=state.renderer.load();
        if(!render::HasRenderer(lifecycle)||!SameComObject(native_.source_swap_chain,chain))return false;
        state.completed_ui_frame=false;
        SelectPendingResizeQueue(state,count,queues,validate);native_.renderer_before_resize=lifecycle;state.renderer=RendererLifecycle::ResizePending;
        if(!DrainFramesForResize(state)||(native_.frame_aux&&!native_.frame_aux->Release(100))){ClearPendingResizeQueue(state);state.renderer=lifecycle;return false;}return true;
    }
    void AfterResize(EmbeddedState& state,IDXGISwapChain*,bool affected,HRESULT result)override{
        if(!affected)return;std::scoped_lock lock(state.render_mutex);CompleteResize(state,result);ClearPendingResizeQueue(state);
        if(SUCCEEDED(result))UpdateOutputArea(state);else state.renderer=native_.renderer_before_resize;
    }
    void FinishResizeEvidenceHandoff(EmbeddedState& state,IDXGISwapChain*,bool success)noexcept override{
        if (!success) return;
        try {
            std::scoped_lock lock(state.render_mutex);
            if (state.renderer.load() != RendererLifecycle::ResizePending) return;
            RearmSmokeProbeAfterResize(native_.pixel_probe.policy);
            state.renderer = native_.renderer_before_resize;
        } catch (...) {
            state.renderer = RendererLifecycle::DeviceLost;
        }
    }
    void HandlePresentResult(EmbeddedState& state,IDXGISwapChain* chain,HRESULT result)override{
        if(result!=DXGI_ERROR_DEVICE_REMOVED&&result!=DXGI_ERROR_DEVICE_RESET)return;
        std::scoped_lock lock(state.render_mutex);if(SameComObject(native_.source_swap_chain,chain))static_cast<void>(ReleaseGraphics(state,RendererLifecycle::DeviceLost,false));
    }
    bool ReleaseGraphics(EmbeddedState& state,RendererLifecycle final_state,bool force)override{
        state.renderer=final_state;
        if(!native_.device&&!native_.source_swap_chain){
            // Initialization may own heaps, allocators and an event before
            // publishing its device. No GPU work or host UI exists yet.
            native_.shader_descriptors.Reset();
            ReleaseDevice(native_);
            ReleaseSwapChain(state);
            return true;
        }
        if(native_.frame_aux&&!native_.frame_aux->Release())return false;
        if(state.imgui_context&&ImGui::GetCurrentContext()!=state.imgui_context)return false;
        if(!ResolvePendingSubmission(state)||!DrainForShutdown(state))return false;
        if(state.imgui_context)UpdateMenuCursor(state,false);
        if(!RetireHostUi(state,force)||!RestoreEmbeddedInput(state))return false;
        glass::ShutdownRenderer();
        if(native_.initialized){native_.shader_descriptors.ReleaseReserved();ImGui_ImplDX12_Shutdown();native_.initialized=false;}
        native_.shader_descriptors.Reset();ShutdownHostImGui(state);ReleaseDevice(native_);ReleaseSwapChain(state);Release(native_.source_swap_chain);
        state.render_api=EmbeddedRenderApi::None;state.window=nullptr;native_.render_target_format=DXGI_FORMAT_UNKNOWN;state.selected_area=0;return true;
    }
    bool GraphicsActive(const EmbeddedState&)const noexcept override{
        return native_.device||native_.source_swap_chain||native_.initialized||
            native_.render_target_heap||native_.shader_heap||native_.fence||
            native_.fence_event||native_.command_list||!native_.frames.empty();
    }
    void NewFrame(EmbeddedState&)override{ImGui_ImplDX12_NewFrame();}
    void PrepareDrawData(EmbeddedState&,ImDrawData* data)override{glass::PrepareDrawData(data);}
private:
    RendererOptions options_;
    std::chrono::steady_clock::time_point next_auxiliary_refresh_{};
    RenderState native_;
};
}
std::shared_ptr<IEmbeddedRenderer> CreateRenderer(RendererOptions options){return std::make_shared<Renderer>(std::move(options));}
std::shared_ptr<IEmbeddedRenderer> CreateDx12EmbeddedRenderer(RendererOptions options){return CreateRenderer(std::move(options));}
bool ReleaseGraphics(EmbeddedState& state,RendererLifecycle lifecycle,bool force){return state.backend->ReleaseGraphics(state,lifecycle,force);}
std::string DescribeEmbeddedSubmissionTarget(){
    auto* state=g_state.load(std::memory_order_acquire);return state?DescribeCodeAddress(GetState(*state).execute_target):"target=none";
}
}
ABC_NAMESPACE_END
