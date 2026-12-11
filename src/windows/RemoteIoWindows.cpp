#include "lookup/RemoteIo.h"

#include <Windows.h>
#include <wincodec.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>

namespace leviskull {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

struct ComApartment {
    HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() {
        if (SUCCEEDED(status)) {
            CoUninitialize();
        }
    }
};

} // namespace

void Https::Close::operator()(void* handle) const noexcept {
    WinHttpCloseHandle(handle);
}

Https::Https(std::stop_token stop, std::chrono::seconds budget) : mStop(stop), mDeadline(Clock::now() + budget) {
    mSession.reset(WinHttpOpen(
        L"LeviSkull", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    DWORD retries = 1;
    if (mSession
        && (!WinHttpSetTimeouts(mSession.get(), 2000, 2000, 2000, 2500)
            || !WinHttpSetOption(mSession.get(), WINHTTP_OPTION_CONNECT_RETRIES, &retries, sizeof(retries)))) {
        mSession.reset();
    }
}

HttpReply Https::get(std::string_view host, std::string_view path, std::size_t limit, int receive_ms) const {
    if (!mSession || !active()) {
        return {};
    }
    const std::wstring                 wide_host(host.begin(), host.end()), wide_path(path.begin(), path.end());
    const std::unique_ptr<void, Close> connection(
        WinHttpConnect(mSession.get(), wide_host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection) {
        return {};
    }
    const std::unique_ptr<void, Close> request(WinHttpOpenRequest(connection.get(),
                                                                  L"GET",
                                                                  wide_path.c_str(),
                                                                  nullptr,
                                                                  WINHTTP_NO_REFERER,
                                                                  WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                                  WINHTTP_FLAG_SECURE));
    DWORD                              redirect    = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    DWORD                              disabled    = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    DWORD                              max_headers = 16 * 1024;
    if (!request || !WinHttpSetTimeouts(request.get(), 2000, 2000, 2000, receive_ms)
        || !WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect))
        || !WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled))
        || !WinHttpSetOption(request.get(), WINHTTP_OPTION_MAX_RESPONSE_HEADER_SIZE, &max_headers, sizeof(max_headers))
        || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
        || !active() || !WinHttpReceiveResponse(request.get(), nullptr)) {
        return {};
    }

    HttpReply reply;
    DWORD     status_size = sizeof(reply.status);
    if (!WinHttpQueryHeaders(request.get(),
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX,
                             &reply.status,
                             &status_size,
                             WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    if (reply.status != 200) {
        return reply;
    }
    std::array<char, 4096> buffer{};
    while (active()) {
        const auto remaining = limit - reply.body.size();
        DWORD      received  = 0;
        if (!WinHttpReadData(
                request.get(), buffer.data(), static_cast<DWORD>(std::min(remaining, buffer.size() - 1) + 1), &received)
            || received > remaining) {
            return {};
        }
        if (received == 0) {
            return reply;
        }
        reply.body.append(buffer.data(), received);
    }
    return {};
}

std::optional<std::string> detail::decodePngPixels(std::string_view png, int width, int height) {
    const ComApartment            com;
    ComPtr<IWICImagingFactory>    factory;
    ComPtr<IWICStream>            stream;
    ComPtr<IWICBitmapDecoder>     decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter>   converter;
    if ((FAILED(com.status) && com.status != RPC_E_CHANGED_MODE)
        || FAILED(CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf())))
        || FAILED(factory->CreateStream(stream.GetAddressOf()))
        || FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(png.data())),
                                               static_cast<DWORD>(png.size())))
        || FAILED(
            CoCreateInstance(CLSID_WICPngDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(decoder.GetAddressOf())))
        || FAILED(decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand))
        || FAILED(decoder->GetFrame(0, frame.GetAddressOf()))
        || FAILED(factory->CreateFormatConverter(converter.GetAddressOf()))
        || FAILED(converter->Initialize(frame.Get(),
                                        GUID_WICPixelFormat32bppRGBA,
                                        WICBitmapDitherTypeNone,
                                        nullptr,
                                        0.0,
                                        WICBitmapPaletteTypeCustom))) {
        return std::nullopt;
    }

    const auto  stride = static_cast<UINT>(width) * 4;
    const auto  size   = stride * static_cast<UINT>(height);
    std::string rgba(size, '\0');
    UINT        decoded_width  = 0;
    UINT        decoded_height = 0;
    if (FAILED(converter->GetSize(&decoded_width, &decoded_height)) || decoded_width != static_cast<UINT>(width)
        || decoded_height != static_cast<UINT>(height)
        || FAILED(converter->CopyPixels(nullptr, stride, size, reinterpret_cast<BYTE*>(rgba.data())))) {
        return std::nullopt;
    }
    return rgba;
}

} // namespace leviskull
