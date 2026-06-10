#include "HostBridge.h"

#include <oaidl.h>

#include <string>

namespace {

BSTR ToBstr(const std::wstring& s) {
    return SysAllocStringLen(s.c_str(), static_cast<UINT>(s.size()));
}

std::wstring VariantToString(const VARIANT& v) {
    if (v.vt == VT_BSTR && v.bstrVal) {
        return v.bstrVal;
    }
    return L"";
}

} // namespace

HostBridge::~HostBridge() = default;

HRESULT HostBridge::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    if (riid == IID_IUnknown || riid == IID_IDispatch) {
        *ppv = static_cast<IDispatch*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG HostBridge::AddRef() {
    return ++m_refCount;
}

ULONG HostBridge::Release() {
    const ULONG n = --m_refCount;
    if (n == 0) {
        delete this;
    }
    return n;
}

HRESULT HostBridge::GetTypeInfoCount(UINT* pctinfo) {
    if (pctinfo) {
        *pctinfo = 0;
    }
    return S_OK;
}

HRESULT HostBridge::GetTypeInfo(UINT, LCID, ITypeInfo**) {
    return E_NOTIMPL;
}

HRESULT HostBridge::GetIDsOfNames(REFIID, LPOLESTR* rgszNames, UINT cNames, LCID, DISPID* rgDispId) {
    if (!rgDispId) {
        return E_POINTER;
    }
    for (UINT i = 0; i < cNames; ++i) {
        if (_wcsicmp(rgszNames[i], L"requestDataset") == 0) {
            rgDispId[i] = RequestDataset;
        } else if (_wcsicmp(rgszNames[i], L"submitDataset") == 0) {
            rgDispId[i] = SubmitDataset;
        } else {
            return DISP_E_UNKNOWNNAME;
        }
    }
    return S_OK;
}

HRESULT HostBridge::Invoke(DISPID dispIdMember, REFIID, LCID, WORD wFlags, DISPPARAMS* pDispParams,
                           VARIANT* pVarResult, EXCEPINFO*, UINT*) {
    if (!(wFlags & DISPATCH_METHOD)) {
        return DISP_E_MEMBERNOTFOUND;
    }

    auto setResult = [&](const std::wstring& s) {
        if (pVarResult) {
            VariantInit(pVarResult);
            pVarResult->vt = VT_BSTR;
            pVarResult->bstrVal = ToBstr(s);
        }
    };

    if (dispIdMember == RequestDataset) {
        std::wstring datasetId = DatasetStore::kDefaultId;
        if (pDispParams && pDispParams->cArgs >= 1) {
            datasetId = VariantToString(pDispParams->rgvarg[0]);
        }
        if (m_channel) {
            m_channel->PostGridSlice(datasetId, 0, DataChannel::kDefaultGridSliceRows);
            m_channel->PostChartDataset(datasetId, 0, 0);
        }
        setResult(L"{\"ack\":true,\"datasetId\":\"" + datasetId + L"\"}");
        return S_OK;
    }

    if (dispIdMember == SubmitDataset) {
        std::wstring datasetId = DatasetStore::kDefaultId;
        if (pDispParams && pDispParams->cArgs >= 1) {
            datasetId = VariantToString(pDispParams->rgvarg[0]);
        }
        if (m_handler) {
            m_handler(L"{\"op\":\"readyToWrite\",\"datasetId\":\"" + datasetId + L"\"}");
        }
        setResult(L"{\"ack\":true,\"datasetId\":\"" + datasetId + L"\"}");
        return S_OK;
    }

    return DISP_E_MEMBERNOTFOUND;
}
