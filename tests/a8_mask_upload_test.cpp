#include "internal.hpp"

#include <d2d1_1.h>
#include <d2d1helper.h>
#include <d3d11.h>

#include <cstdio>

using lt::ComPtr;

#define CHECK(expression)                                                        \
  do {                                                                           \
    if (!(expression)) {                                                         \
      std::fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #expression); \
      return __LINE__;                                                           \
    }                                                                            \
  } while (false)

namespace {

static_assert(lt::a8_upload_pitch(1) == 4 && lt::a8_upload_pitch(13) == 16 &&
              lt::a8_upload_pitch(15) == 16 && lt::a8_upload_pitch(16) == 16);

// Rows and columns differ from their neighbours, so a mask uploaded with the
// wrong pitch reads back sheared.
bool covered(uint32_t x, uint32_t y) noexcept {
  return (x * 7u + y * 13u) % 5u < 2u;
}

// Tightly packed coverage whose last byte is the last byte of a committed page.
// The page after it is inaccessible, as it can be after a heap block, so an
// upload that reads past the mask faults instead of going unnoticed.
class GuardedCoverage {
 public:
  GuardedCoverage(uint32_t width, uint32_t height) {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const size_t page = info.dwPageSize;
    const size_t bytes = static_cast<size_t>(width) * height;
    const size_t committed = (bytes + page - 1) / page * page;
    base_ = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, committed + page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    DWORD previous = 0;
    if (!base_ || !VirtualProtect(base_ + committed, page, PAGE_NOACCESS, &previous)) return;
    pixels_ = base_ + committed - bytes;
    for (uint32_t y = 0; y < height; ++y) {
      for (uint32_t x = 0; x < width; ++x) {
        pixels_[static_cast<size_t>(y) * width + x] = covered(x, y) ? 255 : 0;
      }
    }
  }
  ~GuardedCoverage() {
    if (base_) VirtualFree(base_, 0, MEM_RELEASE);
  }
  GuardedCoverage(const GuardedCoverage&) = delete;
  GuardedCoverage& operator=(const GuardedCoverage&) = delete;

  const uint8_t* pixels() const noexcept { return pixels_; }

 private:
  uint8_t* base_ = nullptr;
  uint8_t* pixels_ = nullptr;
};

bool readable(const uint8_t* begin, size_t bytes) noexcept {
  const uint8_t* const end = begin + bytes;
  while (begin < end) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(begin, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
      return false;
    }
    begin = static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize;
  }
  return true;
}

// What a driver that copies rows in four-byte words needs, checked without
// one: every row backed by memory to the end of its last word.
int stage_and_check(uint32_t width, uint32_t height) {
  const GuardedCoverage coverage(width, height);
  CHECK(coverage.pixels());
  std::vector<uint8_t> storage;
  const lt::A8Upload upload = lt::stage_a8_upload(coverage.pixels(), width, height, storage);
  CHECK(upload.rows && upload.pitch == lt::a8_upload_pitch(width));
  CHECK(readable(upload.rows, static_cast<size_t>(upload.pitch) * height));
  // A staged copy has to own its last row's padding too; committed memory
  // after a short buffer would only hide the overrun.
  CHECK(upload.rows == coverage.pixels() ||
        (upload.rows == storage.data() &&
         storage.size() >= static_cast<size_t>(upload.pitch) * height));
  bool matches = true;
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      matches = matches &&
          upload.rows[static_cast<size_t>(y) * upload.pitch + x] == (covered(x, y) ? 255 : 0);
    }
  }
  CHECK(matches);
  return 0;
}

int upload_and_read_back(ID2D1DeviceContext* dc, uint32_t width, uint32_t height) {
  const GuardedCoverage coverage(width, height);
  CHECK(coverage.pixels());
  ComPtr<ID2D1Bitmap> mask;
  CHECK(SUCCEEDED(lt::create_a8_mask(dc, coverage.pixels(), width, height,
                                     96.0f, 96.0f, &mask)));
  const D2D1_SIZE_U mask_size = mask->GetPixelSize();
  CHECK(mask_size.width == width && mask_size.height == height);

  const D2D1_PIXEL_FORMAT bgra = D2D1::PixelFormat(
      DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
  ComPtr<ID2D1Bitmap1> target;
  CHECK(SUCCEEDED(dc->CreateBitmap(
      D2D1::SizeU(width, height), nullptr, 0,
      D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, bgra, 96.0f, 96.0f), &target)));
  ComPtr<ID2D1SolidColorBrush> brush;
  CHECK(SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &brush)));
  const D2D1_RECT_F area = D2D1::RectF(0.0f, 0.0f, static_cast<float>(width),
                                       static_cast<float>(height));
  dc->SetTarget(target.Get());
  dc->BeginDraw();
  dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
  dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
  dc->FillOpacityMask(mask.Get(), brush.Get(), D2D1_OPACITY_MASK_CONTENT_GRAPHICS,
                      &area, &area);
  CHECK(SUCCEEDED(dc->EndDraw()));
  dc->SetTarget(nullptr);

  ComPtr<ID2D1Bitmap1> readback;
  CHECK(SUCCEEDED(dc->CreateBitmap(
      D2D1::SizeU(width, height), nullptr, 0,
      D2D1::BitmapProperties1(
          D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, bgra, 96.0f, 96.0f),
      &readback)));
  CHECK(SUCCEEDED(readback->CopyFromBitmap(nullptr, target.Get(), nullptr)));
  D2D1_MAPPED_RECT mapped{};
  CHECK(SUCCEEDED(readback->Map(D2D1_MAP_OPTIONS_READ, &mapped)));
  bool matches = true;
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const uint8_t alpha = mapped.bits[static_cast<size_t>(y) * mapped.pitch + x * 4 + 3];
      matches = matches && (alpha > 127) == covered(x, y);
    }
  }
  readback->Unmap();
  if (!matches) std::fprintf(stderr, "mask %ux%u read back differently\n", width, height);
  CHECK(matches);
  return 0;
}

int run() {
  // Glyph-sized masks; every width modulo four, since drivers that copy rows in
  // four-byte words only overrun the ones that are not a multiple of four.
  const D2D1_SIZE_U sizes[] = {{15, 16}, {9, 14}, {13, 16}, {16, 16}, {6, 11}, {1, 1}, {3, 7}};
  for (const D2D1_SIZE_U& size : sizes) {
    const int result = stage_and_check(size.width, size.height);
    if (result != 0) return result;
  }

  // The real GPU driver's upload path is the one under test; WARP keeps the
  // read-back check running on machines without one.
  ComPtr<ID3D11Device> device;
  for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
    if (SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr))) {
      break;
    }
  }
  CHECK(device);
  ComPtr<IDXGIDevice> dxgi_device;
  CHECK(SUCCEEDED(device.As(&dxgi_device)));
  ComPtr<ID2D1Factory1> factory;
  CHECK(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())));
  ComPtr<ID2D1Device> d2d_device;
  CHECK(SUCCEEDED(factory->CreateDevice(dxgi_device.Get(), &d2d_device)));
  ComPtr<ID2D1DeviceContext> dc;
  CHECK(SUCCEEDED(d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)));

  for (const D2D1_SIZE_U& size : sizes) {
    const int result = upload_and_read_back(dc.Get(), size.width, size.height);
    if (result != 0) return result;
  }
  return 0;
}

}  // namespace

int main() {
  CHECK(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
  const int result = run();
  CoUninitialize();
  return result;
}
