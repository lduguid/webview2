#pragma once

#include "DataChannel.h"
#include "DatasetStore.h"

#include <oaidl.h>
#include <wrl/client.h>

#include <functional>
#include <string>

class HostBridge : public IDispatch {
public:
    using WebMessageHandler = std::function<void(const std::wstring&)>;

    void SetWebMessageHandler(WebMessageHandler handler) { m_handler = std::move(handler); }
    void SetDataChannel(DataChannel* channel) { m_channel = channel; }

    HRESULT QueryInterface(REFIID riid, void** ppv);
    ULONG AddRef();
    ULONG Release();

    HRESULT GetTypeInfoCount(UINT* pctinfo);
    HRESULT GetTypeInfo(UINT iTInfo, LCID lcid, ITypeInfo** ppTInfo);
    HRESULT GetIDsOfNames(REFIID riid, LPOLESTR* rgszNames, UINT cNames, LCID lcid, DISPID* rgDispId);
    HRESULT Invoke(DISPID dispIdMember, REFIID riid, LCID lcid, WORD wFlags, DISPPARAMS* pDispParams,
                   VARIANT* pVarResult, EXCEPINFO* pExcepInfo, UINT* puArgErr);

private:
    ~HostBridge();

    ULONG m_refCount = 1;
    WebMessageHandler m_handler;
    DataChannel* m_channel = nullptr;

    enum MethodId : DISPID {
        RequestDataset = 1,
        SubmitDataset = 2,
    };
};
