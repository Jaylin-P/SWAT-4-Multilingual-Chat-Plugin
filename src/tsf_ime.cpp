#include "tsf_ime.h"
#include "config.h"

#include <msctf.h>
#include <oleauto.h>
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace swat4chat {

namespace {

constexpr CLSID kCLSID_TF_ThreadMgr = {
    0x529A9E6B, 0x6587, 0x4F23, { 0xAB, 0x9E, 0x9C, 0x7D, 0x68, 0x3E, 0x3C, 0x50 }
};
constexpr IID kIID_IUnknown = {
    0x00000000, 0x0000, 0x0000, { 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};
constexpr IID kIID_ITfThreadMgrEx = {
    0x3E90ADE3, 0x7594, 0x4CB0, { 0xBB, 0x58, 0x69, 0x62, 0x8F, 0x5F, 0x45, 0x8C }
};
constexpr IID kIID_ITfSource = {
    0x4EA48A35, 0x60AE, 0x446F, { 0x8F, 0xD6, 0xE6, 0xA8, 0xD8, 0x24, 0x59, 0xF7 }
};
constexpr IID kIID_ITfUIElementMgr = {
    0xEA1EA135, 0x19DF, 0x11D7, { 0xA6, 0xD2, 0x00, 0x06, 0x5B, 0x84, 0x43, 0x5C }
};
constexpr IID kIID_ITfUIElementSink = {
    0xEA1EA136, 0x19DF, 0x11D7, { 0xA6, 0xD2, 0x00, 0x06, 0x5B, 0x84, 0x43, 0x5C }
};
constexpr IID kIID_ITfCandidateListUIElement = {
    0xEA1EA138, 0x19DF, 0x11D7, { 0xA6, 0xD2, 0x00, 0x06, 0x5B, 0x84, 0x43, 0x5C }
};

// Standard immutable Windows SDK ITfCandidateListUIElement ABI (Vista / Win7 / Win8 / Win10 / Win11)
struct MyTfCandidateListUIElement : public ITfUIElement {
    virtual HRESULT STDMETHODCALLTYPE GetUpdatedFlags(DWORD* pdwFlags) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDocumentMgr(ITfDocumentMgr** ppdim) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCount(UINT* puCount) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSelection(UINT* puIndex) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetString(UINT uIndex, BSTR* pstr) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPageIndex(UINT* pIndex, UINT uSize, UINT* puPageCnt) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPageIndex(UINT* pIndex, UINT uPageCnt) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentPage(UINT* puPage) = 0;
};

class UiElementSink final : public ITfUIElementSink {
public:
    UiElementSink(ITfUIElementMgr* uiMgr,
                  TsfCandidateTracker::UseInGameBarFn useInGameBar,
                  TsfCandidateTracker::OnCandidatesFn onCandidates)
        : uiMgr_(uiMgr), useInGameBar_(useInGameBar), onCandidates_(onCandidates) {
        if (uiMgr_) uiMgr_->AddRef();
    }

    ~UiElementSink() {
        if (uiMgr_) {
            uiMgr_->Release();
            uiMgr_ = nullptr;
        }
    }

    void Detach() {
        detached_ = true;
        if (uiMgr_) {
            uiMgr_->Release();
            uiMgr_ = nullptr;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override {
        if (!ppvObject) return E_POINTER;
        if (IsEqualGUID(riid, kIID_IUnknown) || IsEqualGUID(riid, kIID_ITfUIElementSink)) {
            *ppvObject = static_cast<ITfUIElementSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override {
        return static_cast<ULONG>(++refCount_);
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override {
        LONG r = --refCount_;
        if (r <= 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(r);
    }

    HRESULT STDMETHODCALLTYPE BeginUIElement(DWORD dwUIElementId, WINBOOL* pbShow) noexcept override {
        // When chat input is NOT open (or in native windowed mode before fullscreen), stay 100% passive
        // so third-party TSF IMEs (e.g. Sogou IME) are never disturbed during Alt+Tab or gameplay!
        const bool wantInGameBar = (!detached_ && uiMgr_ && useInGameBar_ && useInGameBar_());
        if (!wantInGameBar) {
            if (pbShow) *pbShow = TRUE;
            return S_OK;
        }

        ITfUIElement* elem = nullptr;
        MyTfCandidateListUIElement* cand = nullptr;
        if (SUCCEEDED(uiMgr_->GetUIElement(dwUIElementId, &elem)) && elem) {
            elem->QueryInterface(kIID_ITfCandidateListUIElement, reinterpret_cast<void**>(&cand));
            elem->Release();
        }

        const bool suppressNative = (cand != nullptr);
        if (pbShow) {
            // Only suppress the OS candidate popup for ITfCandidateListUIElement when our D3D9 bar
            // is taking over (Fullscreen or post-Fullscreen recovery); let non-candidate elements pass.
            *pbShow = suppressNative ? FALSE : TRUE;
        }

        if (cand) {
            activeCandElemId_ = dwUIElementId;
            ReadCandidateList(cand);
            cand->Release();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE UpdateUIElement(DWORD dwUIElementId) noexcept override {
        if (detached_ || !uiMgr_) return S_OK;
        const bool drawInGame = (useInGameBar_ && useInGameBar_());
        if (!drawInGame) return S_OK;

        ITfUIElement* elem = nullptr;
        if (FAILED(uiMgr_->GetUIElement(dwUIElementId, &elem)) || !elem) return S_OK;

        MyTfCandidateListUIElement* cand = nullptr;
        HRESULT hr = elem->QueryInterface(kIID_ITfCandidateListUIElement, reinterpret_cast<void**>(&cand));
        elem->Release();
        if (SUCCEEDED(hr) && cand) {
            activeCandElemId_ = dwUIElementId;
            ReadCandidateList(cand);
            cand->Release();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EndUIElement(DWORD dwUIElementId) noexcept override {
        if (!detached_ && dwUIElementId == activeCandElemId_) {
            activeCandElemId_ = 0xFFFFFFFFu;
            if (onCandidates_) {
                onCandidates_({}, 0);
            }
        }
        return S_OK;
    }

private:
    void ReadCandidateList(MyTfCandidateListUIElement* cand) {
        if (!cand || !onCandidates_) return;

        UINT totalCount = 0;
        if (FAILED(cand->GetCount(&totalCount)) || totalCount == 0) {
            onCandidates_({}, 0);
            return;
        }

        UINT curSel = 0;
        if (FAILED(cand->GetSelection(&curSel))) curSel = 0;
        if (curSel >= totalCount) curSel = 0;

        UINT curPage = 0;
        if (FAILED(cand->GetCurrentPage(&curPage))) curPage = 0;

        UINT pageCnt = 0;
        UINT startIdx = 0;
        UINT endIdx = std::min<UINT>(totalCount, 9u);

        if (SUCCEEDED(cand->GetPageIndex(nullptr, 0, &pageCnt)) && pageCnt > 0 && pageCnt <= 128) {
            std::vector<UINT> pages(pageCnt, 0);
            if (SUCCEEDED(cand->GetPageIndex(pages.data(), pageCnt, &pageCnt)) &&
                curPage < pageCnt && pages[curPage] < totalCount) {
                startIdx = pages[curPage];
                if (curPage + 1 < pageCnt && pages[curPage + 1] > startIdx) {
                    endIdx = std::min<UINT>(totalCount, pages[curPage + 1]);
                } else {
                    endIdx = std::min<UINT>(totalCount, startIdx + 9u);
                }
            } else {
                startIdx = (curSel / 9u) * 9u;
                endIdx = std::min<UINT>(totalCount, startIdx + 9u);
            }
        } else {
            startIdx = (curSel / 9u) * 9u;
            endIdx = std::min<UINT>(totalCount, startIdx + 9u);
        }

        if (endIdx > startIdx + 9u) endIdx = startIdx + 9u;

        std::vector<std::wstring> items;
        items.reserve(endIdx > startIdx ? (endIdx - startIdx) : 0);
        for (UINT i = startIdx; i < endIdx; ++i) {
            BSTR bstr = nullptr;
            if (SUCCEEDED(cand->GetString(i, &bstr)) && bstr) {
                items.emplace_back(bstr);
                SysFreeString(bstr);
            }
        }

        int relSel = 0;
        if (curSel >= startIdx && curSel < endIdx) {
            relSel = static_cast<int>(curSel - startIdx);
        }

        if (!loggedFirstRead_ && !items.empty()) {
            loggedFirstRead_ = true;
            DebugLog("TSF candidate list read OK: total=%u pageCount=%u shown=%u sel=%d",
                     (unsigned)totalCount, (unsigned)pageCnt, (unsigned)items.size(), relSel);
        }
        onCandidates_(items, relSel);
    }

    ITfUIElementMgr* uiMgr_ = nullptr;
    TsfCandidateTracker::UseInGameBarFn useInGameBar_ = nullptr;
    TsfCandidateTracker::OnCandidatesFn onCandidates_ = nullptr;
    DWORD activeCandElemId_ = 0xFFFFFFFFu;
    bool detached_ = false;
    bool loggedFirstRead_ = false;
    std::atomic<LONG> refCount_{1};
};

} // namespace

struct TsfCandidateTracker::Impl {
    ITfThreadMgrEx* threadMgr = nullptr;
    ITfSource* source = nullptr;
    UiElementSink* sink = nullptr;
    DWORD cookie = TF_INVALID_COOKIE;
    TfClientId clientId = 0;
    DWORD threadId = 0;
    bool activated = false;
    bool weInitCom = false;
};

TsfCandidateTracker::~TsfCandidateTracker() {
    Uninstall();
}

bool TsfCandidateTracker::Install(UseInGameBarFn useInGameBar, OnCandidatesFn onCandidates) {
    DWORD tid = GetCurrentThreadId();
    if (impl_ && impl_->threadId == tid && impl_->cookie != TF_INVALID_COOKIE) {
        return true;
    }
    if (impl_) {
        Uninstall();
    }

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool weInitCom = (hrCo == S_OK || hrCo == S_FALSE);

    ITfThreadMgrEx* tmEx = nullptr;
    HRESULT hr = CoCreateInstance(kCLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER,
                                  kIID_ITfThreadMgrEx, reinterpret_cast<void**>(&tmEx));
    if (FAILED(hr) || !tmEx) {
        DebugLog("TSF CoCreateInstance(ITfThreadMgrEx) failed: hr=0x%08lX (hrCo=0x%08lX)",
                 (unsigned long)hr, (unsigned long)hrCo);
        if (weInitCom) CoUninitialize();
        return false;
    }

    // CRITICAL: ActivateEx with TF_TMAE_UIELEMENTENABLEDONLY tells Windows TSF/Microsoft Pinyin
    // to send ITfUIElementSink callbacks while keeping standard IMM32 WM_IME_COMPOSITION intact!
    TfClientId clientId = 0;
    HRESULT hrAct = tmEx->ActivateEx(&clientId, TF_TMAE_UIELEMENTENABLEDONLY);
    if (FAILED(hrAct)) {
        DebugLog("TSF ActivateEx(TF_TMAE_UIELEMENTENABLEDONLY) failed: hr=0x%08lX", (unsigned long)hrAct);
        tmEx->Release();
        if (weInitCom) CoUninitialize();
        return false;
    }

    ITfUIElementMgr* uiMgr = nullptr;
    ITfSource* src = nullptr;
    if (FAILED(tmEx->QueryInterface(kIID_ITfUIElementMgr, reinterpret_cast<void**>(&uiMgr))) || !uiMgr ||
        FAILED(tmEx->QueryInterface(kIID_ITfSource, reinterpret_cast<void**>(&src))) || !src) {
        if (src) src->Release();
        if (uiMgr) uiMgr->Release();
        tmEx->Deactivate();
        tmEx->Release();
        if (weInitCom) CoUninitialize();
        return false;
    }

    auto* sink = new UiElementSink(uiMgr, useInGameBar, onCandidates);
    uiMgr->Release();

    DWORD cookie = TF_INVALID_COOKIE;
    hr = src->AdviseSink(kIID_ITfUIElementSink, sink, &cookie);
    if (FAILED(hr) || cookie == TF_INVALID_COOKIE) {
        DebugLog("TSF AdviseSink(ITfUIElementSink) failed: hr=0x%08lX", (unsigned long)hr);
        sink->Detach();
        sink->Release();
        src->Release();
        tmEx->Deactivate();
        tmEx->Release();
        if (weInitCom) CoUninitialize();
        return false;
    }

    impl_ = new Impl();
    impl_->threadMgr = tmEx;
    impl_->source = src;
    impl_->sink = sink;
    impl_->cookie = cookie;
    impl_->clientId = clientId;
    impl_->threadId = tid;
    impl_->activated = true;
    impl_->weInitCom = weInitCom;
    DebugLog("TSF ITfUIElementSink activated (UIELEMENTENABLEDONLY) on thread %lu (cid=%lu, cookie=%lu)",
             (unsigned long)tid, (unsigned long)clientId, (unsigned long)cookie);
    return true;
}

void TsfCandidateTracker::Uninstall() {
    if (!impl_) return;
    if (impl_->source && impl_->cookie != TF_INVALID_COOKIE) {
        impl_->source->UnadviseSink(impl_->cookie);
        impl_->cookie = TF_INVALID_COOKIE;
    }
    if (impl_->sink) {
        impl_->sink->Detach();
        impl_->sink->Release();
        impl_->sink = nullptr;
    }
    if (impl_->source) {
        impl_->source->Release();
        impl_->source = nullptr;
    }
    if (impl_->threadMgr) {
        if (impl_->activated) {
            impl_->threadMgr->Deactivate();
            impl_->activated = false;
        }
        impl_->threadMgr->Release();
        impl_->threadMgr = nullptr;
    }
    bool uninit = impl_->weInitCom;
    delete impl_;
    impl_ = nullptr;
    if (uninit) {
        CoUninitialize();
    }
}

} // namespace swat4chat
