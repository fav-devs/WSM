#pragma once
#include "../shlobj.h"
namespace Microsoft::WRL {
template <typename T> class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { if (p_) p_->Release(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    T* operator->() const { return p_; }
    T** operator&() { return &p_; }
    T* Get() const { return p_; }
    template <typename U> HRESULT As(U** other) const { return p_->QueryInterface(uuid_of<U>(), reinterpret_cast<void**>(other)); }   // &ComPtr<U> in WRL
private:
    T* p_ = nullptr;
};
}  // namespace Microsoft::WRL
