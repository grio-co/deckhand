// Windows video decoder, still-picture reader and test-movie writer: Media Foundation Source Reader (software decode with the
// reader's own video processing converting to RGB32), WIC for pictures, the Sink Writer for the test movie.
//
// Threading follows the other decoders (threaded_source.hpp): the decoder thread owns the reader. open() runs on the calling
// thread only to probe size, rate and length; the reader that decodes is created lazily on the decoder thread inside the
// first seek(), together with that thread's COM/Media Foundation start-up, and released there.
// RGB32 is B,G,R,X in memory, the layout of Frame; the unused byte is forced to 255. The native type's MF_MT_VIDEO_ROTATION
// (read as the clockwise turn that makes the picture upright) is applied on the CPU through orientation.hpp. Pictures larger than 1280 on the long side are scaled down on the CPU after conversion.
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <objbase.h>
#include <propidl.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "deckhand/video/compositor.hpp"
#include "deckhand/video/orientation.hpp"
#include "deckhand/video/source.hpp"
#include "deckhand/video/testing.hpp"
#include "image_internal.hpp"
#include "threaded_source.hpp"

namespace deckhand::video {
namespace {

constexpr int kMaxLongSide = 1280;

std::wstring widen(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// Minimal COM smart pointer: Release on every path.
template <class T>
class Com {
 public:
  Com() = default;
  Com(const Com&) = delete;
  Com& operator=(const Com&) = delete;
  ~Com() { reset(); }
  void reset() {
    if (p_) p_->Release();
    p_ = nullptr;
  }
  T** put() {
    reset();
    return &p_;
  }
  T* operator->() const { return p_; }
  T* get() const { return p_; }
  explicit operator bool() const { return p_ != nullptr; }

 private:
  T* p_ = nullptr;
};

// COM and Media Foundation for the calling thread for as long as the object lives.
class MfSession {
 public:
  MfSession() {
    const HRESULT c = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    com_ = SUCCEEDED(c);  // RPC_E_CHANGED_MODE: the thread is already in an apartment; carry on without owning it
    mf_ = MFStartup(MF_VERSION, MFSTARTUP_LITE);
  }
  ~MfSession() {
    if (SUCCEEDED(mf_)) MFShutdown();
    if (com_) CoUninitialize();
  }
  MfSession(const MfSession&) = delete;
  MfSession& operator=(const MfSession&) = delete;
  bool ok() const { return SUCCEEDED(mf_); }

 private:
  bool com_ = false;
  HRESULT mf_ = E_FAIL;
};

constexpr DWORD kVideoStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

// Reader with video processing enabled (YUV to RGB conversion) for a file. Pass `want_rgb` to ask for RGB32 output.
HRESULT open_reader(const std::wstring& wpath, bool want_rgb, Com<IMFSourceReader>& reader) {
  Com<IMFByteStream> stream;
  HRESULT hr = MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, wpath.c_str(), stream.put());
  if (FAILED(hr)) return hr;
  Com<IMFAttributes> sattrs;
  if (SUCCEEDED(stream->QueryInterface(IID_IMFAttributes, reinterpret_cast<void**>(sattrs.put()))))
    sattrs->SetString(MF_BYTESTREAM_ORIGIN_NAME, wpath.c_str());  // lets Media Foundation choose by extension too
  Com<IMFAttributes> attrs;
  hr = MFCreateAttributes(attrs.put(), 2);
  if (FAILED(hr)) return hr;
  attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
  attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, FALSE);  // software decode: system-memory frames
  hr = MFCreateSourceReaderFromByteStream(stream.get(), attrs.get(), reader.put());
  if (FAILED(hr)) return hr;
  reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
  hr = reader->SetStreamSelection(kVideoStream, TRUE);
  if (FAILED(hr)) return hr;
  if (want_rgb) {
    Com<IMFMediaType> t;
    hr = MFCreateMediaType(t.put());
    if (FAILED(hr)) return hr;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = reader->SetCurrentMediaType(kVideoStream, nullptr, t.get());
  }
  return hr;
}

void unpack_size(UINT64 v, int* a, int* b) {
  *a = static_cast<int>(v >> 32);
  *b = static_cast<int>(v & 0xFFFFFFFFu);
}

class MfBackend {
 public:
  ~MfBackend() {
    reader_.reset();  // before the session that owns this thread's Media Foundation start-up
    session_.reset();
  }

  // Probe on the calling thread: size, frame rate, length.
  bool open(const std::string& path, ClipInfo* info, std::string* err) {
    wpath_ = widen(path);
    MfSession session;
    if (!session.ok()) return fail(err, "Media Foundation is not available");
    Com<IMFSourceReader> r;
    const HRESULT hr = open_reader(wpath_, true, r);
    if (FAILED(hr)) {
      if (hr == MF_E_INVALIDMEDIATYPE || hr == MF_E_INVALIDSTREAMNUMBER || hr == MF_E_NOT_FOUND)
        return fail(err, "the file has no video track");
      return fail(err, "cannot read the video file");
    }
    Com<IMFMediaType> nat;
    int w = 0, h = 0;
    UINT64 sz = 0, fr = 0;
    if (SUCCEEDED(r->GetNativeMediaType(kVideoStream, 0, nat.put()))) {
      if (SUCCEEDED(nat->GetUINT64(MF_MT_FRAME_SIZE, &sz))) unpack_size(sz, &w, &h);
      if (SUCCEEDED(nat->GetUINT64(MF_MT_FRAME_RATE, &fr))) {
        int num = 0, den = 0;
        unpack_size(fr, &num, &den);
        if (num > 0 && den > 0) fps_ = static_cast<double>(num) / den;
      }
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    double dur = 0;
    if (SUCCEEDED(r->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &pv)) &&
        pv.vt == VT_UI8)
      dur = static_cast<double>(pv.uhVal.QuadPart) / 1e7;
    PropVariantClear(&pv);
    // Rotation of phone video: MF_MT_VIDEO_ROTATION on the native type (0, 90, 180, 270; absent = 0). MF describes how far the
    // stored content is turned counter-clockwise, so the upright picture needs that many degrees clockwise.
    UINT32 rot = 0;
    if (nat && SUCCEEDED(nat->GetUINT32(MF_MT_VIDEO_ROTATION, &rot))) orient_ = make_orientation(static_cast<double>(rot), false);
    if (w > 0 && h > 0) oriented_size(orient_, w, h, &w, &h);
    info->path = path;
    info->width = w;
    info->height = h;
    info->duration = std::isfinite(dur) && dur > 0 ? dur : 0;
    info->fps = fps_ > 0 ? fps_ : 30.0;
    if (w <= 0 || h <= 0 || info->duration <= 0) return fail(err, "the video file has no usable size or duration");
    return true;  // `r` and the session end here; the decoder thread opens its own
  }

  bool seek(double t, std::string* err) {
    if (!ensure(err)) return false;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = static_cast<LONGLONG>(std::llround(std::max(0.0, t) * 1e7));
    const HRESULT hr = reader_->SetCurrentPosition(GUID_NULL, pv);
    PropVariantClear(&pv);
    if (FAILED(hr)) return fail(err, "cannot seek in the video file");
    return true;
  }

  int next(FramePtr* out, std::string* err) {
    if (!reader_) {
      if (err) *err = "the video reader is not open";
      return -1;
    }
    for (int tries = 0; tries < 64; ++tries) {
      DWORD actual = 0, flags = 0;
      LONGLONG ts = 0;
      Com<IMFSample> sample;
      const HRESULT hr = reader_->ReadSample(kVideoStream, 0, &actual, &flags, &ts, sample.put());
      if (FAILED(hr)) {
        if (err) *err = "cannot decode the video";
        return -1;
      }
      if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) read_type();
      if (flags & MF_SOURCE_READERF_ERROR) {
        if (err) *err = "cannot decode the video";
        return -1;
      }
      if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return 0;
      if (!sample) continue;  // a gap or stream tick
      FramePtr f = convert(sample.get(), static_cast<double>(ts) / 1e7);
      if (!f) {
        if (err) *err = "cannot read the decoded picture";
        return -1;
      }
      *out = std::move(f);
      return 1;
    }
    return 0;
  }

 private:
  static bool fail(std::string* err, const char* m) {
    if (err) *err = m;
    return false;
  }

  bool ensure(std::string* err) {
    if (reader_) return true;
    session_ = std::make_unique<MfSession>();
    if (!session_->ok()) return fail(err, "Media Foundation is not available");
    if (FAILED(open_reader(wpath_, true, reader_))) {
      reader_.reset();
      return fail(err, "cannot read the video file");
    }
    read_type();
    return width_ > 0 && height_ > 0 ? true : fail(err, "the video file has no usable size");
  }

  void read_type() {
    Com<IMFMediaType> t;
    if (FAILED(reader_->GetCurrentMediaType(kVideoStream, t.put()))) return;
    UINT64 sz = 0;
    if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_SIZE, &sz))) unpack_size(sz, &width_, &height_);
    UINT32 st = 0;
    stride_ = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &st)) ? static_cast<std::int32_t>(st) : width_ * 4;
    if (stride_ == 0) stride_ = width_ * 4;
  }

  FramePtr convert(IMFSample* sample, double time) {
    if (width_ <= 0 || height_ <= 0) return nullptr;
    Com<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(buf.put()))) return nullptr;
    const std::uint8_t* scan0 = nullptr;
    LONG pitch = 0;
    BYTE* base = nullptr;
    Com<IMF2DBuffer> b2;
    bool locked2d = false, locked1d = false;
    if (SUCCEEDED(buf->QueryInterface(IID_IMF2DBuffer, reinterpret_cast<void**>(b2.put()))) &&
        SUCCEEDED(b2->Lock2D(&base, &pitch))) {
      locked2d = true;
      scan0 = base;  // first (top) row; the pitch is negative for a bottom-up buffer
    } else {
      DWORD maxlen = 0, curlen = 0;
      if (FAILED(buf->Lock(&base, &maxlen, &curlen))) return nullptr;
      locked1d = true;
      pitch = stride_;
      scan0 = pitch < 0 ? base + static_cast<std::size_t>(height_ - 1) * static_cast<std::size_t>(-pitch) : base;
      if (curlen < static_cast<DWORD>(std::abs(pitch)) * static_cast<DWORD>(height_)) {
        buf->Unlock();
        return nullptr;
      }
    }
    auto f = std::make_shared<Frame>();
    f->width = width_;
    f->height = height_;
    f->time = std::max(0.0, time);
    f->bgra.resize(static_cast<std::size_t>(width_) * height_ * 4);
    for (int y = 0; y < height_; ++y) {
      const std::uint8_t* s = scan0 + static_cast<std::ptrdiff_t>(y) * pitch;
      std::uint8_t* d = f->bgra.data() + static_cast<std::size_t>(y) * width_ * 4;
      std::memcpy(d, s, static_cast<std::size_t>(width_) * 4);
      for (int x = 3; x < width_ * 4; x += 4) d[x] = 255;
    }
    if (locked2d) b2->Unlock2D();
    if (locked1d) buf->Unlock();
    if (std::max(width_, height_) > kMaxLongSide) {
      const double k = static_cast<double>(kMaxLongSide) / std::max(width_, height_);
      const int ow = std::max(2, static_cast<int>(width_ * k) & ~1);
      const int oh = std::max(2, static_cast<int>(height_ * k) & ~1);
      FramePtr scaled = fit_frame(f, ow, oh);
      if (scaled) f = std::const_pointer_cast<Frame>(scaled);
    }
    if (!orient_.identity()) return std::make_shared<Frame>(orient_frame(*f, orient_));
    return f;
  }

  std::wstring wpath_;
  double fps_ = 0;
  std::unique_ptr<MfSession> session_;  // the decoder thread's (declared before the reader it must outlive)
  Com<IMFSourceReader> reader_;
  int width_ = 0, height_ = 0;
  std::int32_t stride_ = 0;
  Orientation orient_;
};

}  // namespace

bool video_decoding_available() { return true; }

std::unique_ptr<FrameSource> open_video_file(const std::string& path, std::string* error) {
  auto be = std::make_unique<MfBackend>();
  ClipInfo info;
  std::string err;
  if (!be->open(path, &info, &err)) {
    if (error) *error = err;
    return nullptr;
  }
  return std::make_unique<detail::ThreadedVideoSource<MfBackend>>(std::move(be), std::move(info));
}

namespace detail {

// Pictures through WIC (PNG, JPEG, BMP, GIF, TIFF, and HEIC when the system has the extension). Transparent pixels end up
// black, like on macOS.
bool decode_image_platform(const std::string& path, Frame* out, std::string* error) {
  auto fail = [&](const char* m) {
    if (error) *error = m;
    return false;
  };
  const HRESULT c = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool own_com = SUCCEEDED(c);
  bool ok = false;
  {
    Com<IWICImagingFactory> factory;
    Com<IWICBitmapDecoder> dec;
    Com<IWICBitmapFrameDecode> frame;
    Com<IWICFormatConverter> conv;
    do {
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                  reinterpret_cast<void**>(factory.put()))))
        break;
      const std::wstring wp = widen(path);
      if (FAILED(factory->CreateDecoderFromFilename(wp.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, dec.put())))
        break;
      if (FAILED(dec->GetFrame(0, frame.put()))) break;
      UINT w = 0, h = 0;
      if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) break;
      if (FAILED(factory->CreateFormatConverter(conv.put()))) break;
      if (FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                  WICBitmapPaletteTypeCustom)))
        break;
      out->width = static_cast<int>(w);
      out->height = static_cast<int>(h);
      out->bgra.assign(static_cast<std::size_t>(w) * h * 4, 0);
      if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(out->bgra.size()), out->bgra.data()))) break;
      for (std::size_t i = 3; i < out->bgra.size(); i += 4) out->bgra[i] = 255;
      ok = true;
    } while (false);
  }
  if (own_com) CoUninitialize();
  return ok ? true : fail("cannot decode picture");
}

}  // namespace detail

// Test movie: H.264 in an MP4 or MOV file through the Sink Writer (frame i is grey 10 + 8*i). False when the system has no
// H.264 encoder or the writer refuses; the test then skips.
namespace {
bool write_movie(const std::string& path, int width, int height, int frames, double fps, bool quadrants, int rotation_cw,
                 std::string* error) {
  auto fail = [&](const char* m) {
    if (error) *error = m;
    return false;
  };
  if (width <= 0 || height <= 0 || frames <= 0 || fps <= 0) return fail("bad arguments");
  MfSession session;
  if (!session.ok()) return fail("Media Foundation is not available");
  const std::wstring wp = widen(path);
  DeleteFileW(wp.c_str());
  Com<IMFAttributes> attrs;
  if (FAILED(MFCreateAttributes(attrs.put(), 1))) return fail("no attributes");
  attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, FALSE);
  Com<IMFSinkWriter> writer;
  if (FAILED(MFCreateSinkWriterFromURL(wp.c_str(), nullptr, attrs.get(), writer.put()))) return fail("cannot create the writer");
  const UINT64 rate_num = static_cast<UINT64>(std::llround(fps * 1000)), rate_den = 1000;
  const UINT32 bitrate = 4000000;
  DWORD stream = 0;
  {
    Com<IMFMediaType> out_t;
    if (FAILED(MFCreateMediaType(out_t.put()))) return fail("no media type");
    out_t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out_t->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    out_t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out_t->SetUINT64(MF_MT_FRAME_SIZE, (static_cast<UINT64>(width) << 32) | static_cast<UINT32>(height));
    out_t->SetUINT64(MF_MT_FRAME_RATE, (rate_num << 32) | rate_den);
    out_t->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, (static_cast<UINT64>(1) << 32) | 1u);
    if (rotation_cw != 0) out_t->SetUINT32(MF_MT_VIDEO_ROTATION, static_cast<UINT32>(rotation_cw));
    if (FAILED(writer->AddStream(out_t.get(), &stream))) return fail("no H.264 encoder");
  }
  {
    Com<IMFMediaType> in_t;
    if (FAILED(MFCreateMediaType(in_t.put()))) return fail("no media type");
    in_t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    in_t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    in_t->SetUINT64(MF_MT_FRAME_SIZE, (static_cast<UINT64>(width) << 32) | static_cast<UINT32>(height));
    in_t->SetUINT64(MF_MT_FRAME_RATE, (rate_num << 32) | rate_den);
    in_t->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, (static_cast<UINT64>(1) << 32) | 1u);
    if (quadrants) in_t->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(width * 4));  // top-down rows
    if (FAILED(writer->SetInputMediaType(stream, in_t.get(), nullptr))) return fail("the encoder rejects RGB input");
  }
  if (FAILED(writer->BeginWriting())) return fail("cannot start writing");
  const DWORD bytes = static_cast<DWORD>(width) * static_cast<DWORD>(height) * 4;
  const LONGLONG dur = static_cast<LONGLONG>(std::llround(1e7 / fps));
  for (int i = 0; i < frames; ++i) {
    Com<IMFMediaBuffer> buf;
    Com<IMFSample> sample;
    if (FAILED(MFCreateMemoryBuffer(bytes, buf.put()))) return fail("no buffer");
    BYTE* p = nullptr;
    if (FAILED(buf->Lock(&p, nullptr, nullptr))) return fail("cannot lock the buffer");
    const std::uint8_t g = static_cast<std::uint8_t>(std::min(255, 10 + 8 * i));
    for (DWORD k = 0; k < bytes; k += 4) {
      p[k] = p[k + 1] = p[k + 2] = g;
      p[k + 3] = 255;
    }
    if (quadrants) {
      // top left red, top right green, bottom left blue, bottom right white (B,G,R,X in memory)
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
          BYTE* q = p + (static_cast<std::size_t>(y) * width + x) * 4;
          const bool right = x >= width / 2, bottom = y >= height / 2;
          const bool white = right && bottom;
          q[0] = (white || (bottom && !right)) ? 255 : 0;
          q[1] = (white || (right && !bottom)) ? 255 : 0;
          q[2] = (white || (!right && !bottom)) ? 255 : 0;
        }
    }
    buf->Unlock();
    buf->SetCurrentLength(bytes);
    if (FAILED(MFCreateSample(sample.put()))) return fail("no sample");
    sample->AddBuffer(buf.get());
    sample->SetSampleTime(static_cast<LONGLONG>(std::llround(i * 1e7 / fps)));
    sample->SetSampleDuration(dur);
    if (FAILED(writer->WriteSample(stream, sample.get()))) return fail("the encoder failed");
  }
  if (FAILED(writer->Finalize())) return fail("cannot finish the movie");
  return true;
}

}  // namespace

bool write_test_video(const std::string& path, int width, int height, int frames, double fps, std::string* error) {
  return write_movie(path, width, height, frames, fps, false, 0, error);
}

// The Sink Writer can store a rotation (MF_MT_VIDEO_ROTATION) but no mirroring: those requests report false and the test skips.
bool write_test_video_oriented(const std::string& path, int width, int height, int frames, double fps, int clockwise_degrees,
                               bool mirror, std::string* error) {
  if (mirror) {
    if (error) *error = "mirroring cannot be stored through Media Foundation";
    return false;
  }
  const int q = ((clockwise_degrees % 360) + 360) % 360;
  return write_movie(path, width, height, frames, fps, true, q, error);
}

}  // namespace deckhand::video
#endif
