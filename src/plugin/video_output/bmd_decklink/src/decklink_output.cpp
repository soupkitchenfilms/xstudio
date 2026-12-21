// SPDX-License-Identifier: Apache-2.0
#include "decklink_output.hpp"
#include "decklink_plugin.hpp"
#include "xstudio/utility/logging.hpp"
#include "xstudio/utility/chrono.hpp"
#include "xstudio/utility/string_helpers.hpp"
#include "xstudio/enums.hpp"
#include <QScopeGuard>
#include <iostream>
#include <half.h>
#include <thread>

#ifdef __linux__
#include <dlfcn.h>
#define kDeckLinkAPI_Name "libDeckLinkAPI.so"
#endif

using namespace xstudio::bm_decklink_plugin_1_0;

// Uncomment to use this debug timer to see how the frame conversion is performing
namespace {

class LogBot {
  public:
    std::map<std::string, std::vector<int64_t>> frame_times_;
    void log(const std::string l, int64_t t) {
        frame_times_[l].push_back(t);
        if ((frame_times_[l].size() % 24) == 0) {
            int64_t total = 0;
            for (auto v : frame_times_[l])
                total += v;
            std::cerr << "Average time for " << l << ": "
                      << double(total / frame_times_[l].size()) / 1000.0 << "ms\n";
            frame_times_[l].clear();
        }
    }
};
static LogBot s_logBot;

class TimeLogger {
  public:
    TimeLogger(const std::string label)
        : label_(std::move(label)), start_time_(std::chrono::high_resolution_clock::now()) {}
    ~TimeLogger() {
        s_logBot.log(
            label_,
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::high_resolution_clock::now() - start_time_)
                .count());
    }
    std::string label_;
    std::chrono::high_resolution_clock::time_point start_time_;
};
} // namespace

void DecklinkOutput::check_decklink_installation() {

    // here we try to open the decklink driver libs. If they are not installed
    // on the system abort construction of the plugin (caught by plugin manager)
    // The reason we do this is that we don't want the plugin to be available at
    // all in the UI if the drivers aren't present, as it would just lead to
    // user confusion and support requests about why the plugin doesn't work.
#ifdef __APPLE__
    CFURLRef bundleURL = CFURLCreateWithFileSystemPath(
        kCFAllocatorDefault,
        CFSTR("/Library/Frameworks/DeckLinkAPI.framework"),
        kCFURLPOSIXPathStyle,
        true);
    bool drivers_found = false;
    if (bundleURL) {
        CFBundleRef bundle = CFBundleCreate(kCFAllocatorDefault, bundleURL);
        drivers_found      = (bundle != nullptr);
        if (bundle)
            CFRelease(bundle);
        CFRelease(bundleURL);
    }
    if (!drivers_found) {
        throw std::runtime_error("drivers not found.");
        return;
    }
#elif defined(__linux__)
    if (!dlopen(kDeckLinkAPI_Name, RTLD_NOW | RTLD_GLOBAL)) {
        throw std::runtime_error("drivers not found.");
        return;
    }
#else // Windows
    IDeckLinkIterator *pDLIterator = nullptr;
    HRESULT result;
    result = CoCreateInstance(
        CLSID_CDeckLinkIterator,
        nullptr,
        CLSCTX_ALL,
        IID_IDeckLinkIterator,
        (void **)&pDLIterator);
    if (FAILED(result)) {
        throw std::runtime_error("drivers not found.");
    }

    pDLIterator->Release();
#endif
}

DecklinkOutput::DecklinkOutput(BMDecklinkPlugin *decklink_xstudio_plugin)
    : decklink_xstudio_plugin_(decklink_xstudio_plugin) {

    init_decklink();
}

DecklinkOutput::~DecklinkOutput() {

    if (decklink_output_interface_ != nullptr) {

        spdlog::info("Stopping Decklink output loop.");

        retire_playback();
        decklink_output_interface_->StopScheduledPlayback(0, nullptr, 0);
        decklink_output_interface_->DisableVideoOutput();
        decklink_output_interface_->DisableAudioOutput();

        decklink_output_interface_->Release();
    }
    if (decklink_interface_ != nullptr) {
        decklink_interface_->Release();
    }
    if (output_callback_ != nullptr) {
        output_callback_->Release();
    }

    if (frame_converter_ != nullptr) {
        frame_converter_->Release();
    }

    if (intermediate_frame_ != nullptr) {
        intermediate_frame_->Release();
    }
    spdlog::info("Closing Decklink Output");
}

void DecklinkOutput::set_preroll() {
    IDeckLinkMutableVideoFrame *decklink_video_frame = nullptr;

    // Set 3 frame preroll
    try {

        for (uint32_t i = 0; i < 3; i++) {

            int32_t rowBytes;
            if (decklink_output_interface_->RowBytesForPixelFormat(
                    current_pix_format_, frame_width_, &rowBytes) != S_OK) {
                throw std::runtime_error("Failed on call to RowBytesForPixelFormat.");
            }

            // Flip frame vertical, because OpenGL rendering starts from left bottom corner
            if (decklink_output_interface_->CreateVideoFrame(
                    frame_width_,
                    frame_height_,
                    rowBytes,
                    current_pix_format_,
                    bmdFrameFlagFlipVertical,
                    &decklink_video_frame) != S_OK)
                throw std::runtime_error("Failed on CreateVideoFrame");

            auto metadata = hdr_metadata_;
            if (metadata.EOTF < 0)
                metadata.EOTF = 0;
            try {
                update_frame_metadata(decklink_video_frame, metadata);
            } catch (const std::exception &e) {
                spdlog::warn("Decklink: preroll frame sent without metadata: {}", e.what());
            }
            {
                std::lock_guard lock(playback_mutex_);
                playback_frames_.insert(decklink_video_frame);
            }

            constexpr int max_attempts = 5;
            for (int attempt = 1; ; ++attempt) {
                if (decklink_output_interface_->ScheduleVideoFrame(
                        decklink_video_frame,
                        uiTotalFrames * frame_duration_,
                        frame_duration_,
                        frame_timescale_) == S_OK)
                    break;
                if (attempt == max_attempts)
                    throw std::runtime_error("Failed to schedule preroll frame");
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }

            /* The local reference to the IDeckLinkVideoFrame is released here, as the ownership
             * has now been passed to the DeckLinkAPI via ScheduleVideoFrame.
             *
             * After the API has finished with the frame, it is returned to the application via
             * ScheduledFrameCompleted. In ScheduledFrameCompleted, this application updates the
             * video frame and passes it to ScheduleVideoFrame, returning ownership to the
             * DeckLink API.
             */
            decklink_video_frame->Release();
            decklink_video_frame = nullptr;

            uiTotalFrames++;
        }
    } catch (...) {

        if (decklink_video_frame) {
            decklink_video_frame->Release();
            decklink_video_frame = nullptr;
        }
        throw;
    }
}

void DecklinkOutput::make_intermediate_frame() {

    // We need to support some othe pixel formats less likely to be needed but
    // nevertheless possibly required. For this we convert to BMD 12 bit RGB
    // (which seems to be the most efficient conversion on our side) and then
    // use Decklink API to convert from that to the desired output format.
    int32_t referenceBytesPerRow;

    HRESULT result = decklink_output_interface_->RowBytesForPixelFormat(
        bmdFormat12BitRGBLE, frame_width_, &referenceBytesPerRow);

    if (result != S_OK) {
        throw std::runtime_error("Failed to get row bytes for reference video frame");
    }

    if (intermediate_frame_) {
        if (intermediate_frame_->GetWidth() != frame_width_ ||
            intermediate_frame_->GetHeight() != frame_height_) {
            intermediate_frame_->Release();
            intermediate_frame_ = nullptr;
        }
    }

    if (!intermediate_frame_) {
        // Create a black frame in 8 bit YUV and convert to desired format
        result = decklink_output_interface_->CreateVideoFrame(
            frame_width_,
            frame_height_,
            referenceBytesPerRow,
            bmdFormat12BitRGBLE,
            bmdFrameFlagDefault,
            &intermediate_frame_);

        if (result != S_OK) {
            throw std::runtime_error("Failed to create reference video frame");
        }
    }
}


bool DecklinkOutput::init_decklink() {
    bool bSuccess = false;

    IDeckLinkIterator *decklink_iterator = nullptr;

    try {

#ifdef _WIN32
        HRESULT result;
        result = CoCreateInstance(
            CLSID_CDeckLinkIterator,
            nullptr,
            CLSCTX_ALL,
            IID_IDeckLinkIterator,
            (void **)&decklink_iterator);
        if (FAILED(result)) {
            throw std::runtime_error(
                "Please install the Blackmagic DeckLink drivers to use the features of this "
                "application.This application requires the DeckLink drivers installed.");
            return false;
        }
#else
        decklink_iterator = CreateDeckLinkIteratorInstance();
#endif
        if (decklink_iterator == nullptr) {
            throw std::runtime_error(
                "This plugin requires the DeckLink drivers installed. Please install the "
                "Blackmagic DeckLink drivers to use the features of this plugin.");
        }

        if (decklink_iterator->Next(&decklink_interface_) != S_OK) {
            throw std::runtime_error(
                "This plugin requires a DeckLink device. You will not be able to use the "
                "features of this plugin until a DeckLink device is installed.");
        }

        if (decklink_interface_->QueryInterface(
                IID_IDeckLinkOutput, (void **)&decklink_output_interface_) != S_OK) {
            throw std::runtime_error("QueryInterface failed.");
        }

        output_callback_ = new AVOutputCallback(this);
        if (output_callback_ == nullptr)
            throw std::runtime_error("Failed to create Video Output Callback.");

        if (decklink_output_interface_->SetScheduledFrameCompletionCallback(output_callback_) !=
            S_OK)
            throw std::runtime_error("SetScheduledFrameCompletionCallback failed.");

        if (decklink_output_interface_->SetAudioCallback(output_callback_) != S_OK)
            throw std::runtime_error("SetAudioCallback failed.");

#ifdef _WIN32
        // Create an IDeckLinkVideoConversion interface object to provide pixel format
        // conversion of video frame.
        result = CoCreateInstance(
            CLSID_CDeckLinkVideoConversion,
            nullptr,
            CLSCTX_ALL,
            IID_IDeckLinkVideoConversion,
            (void **)&frame_converter_);
        if (FAILED(result)) {
            throw std::runtime_error(
                "A DeckLink Video Conversion interface could not be created.");
        }

#else

        frame_converter_ = CreateVideoConversionInstance();

#endif

        bSuccess = true;

        query_display_modes();

    } catch (std::exception &e) {

        report_error(e.what());

        if (decklink_output_interface_ != nullptr) {
            decklink_output_interface_->Release();
            decklink_output_interface_ = nullptr;
        }
        if (decklink_interface_ != nullptr) {
            decklink_interface_->Release();
            decklink_interface_ = nullptr;
        }
        if (output_callback_ != nullptr) {
            output_callback_->Release();
            output_callback_ = nullptr;
        }

        if (decklink_iterator != nullptr) {
            decklink_iterator->Release();
            decklink_iterator = nullptr;
        }
        throw;
    }


    decklink_iterator->Release();
    return bSuccess;
}

void DecklinkOutput::query_display_modes() {

    IDeckLinkDisplayModeIterator *display_mode_iterator = nullptr;
    IDeckLinkDisplayMode *display_mode                  = nullptr;

    try {

        // Get first avaliable video mode for Output
        if (decklink_output_interface_->GetDisplayModeIterator(&display_mode_iterator) ==
            S_OK) {

            while (display_mode_iterator->Next(&display_mode) == S_OK) {
                const auto release_mode =
                    qScopeGuard([display_mode] { display_mode->Release(); });

                DECKLINK_STR modeName = nullptr;
                display_mode->GetName(&modeName);
                std::string buf = decklink_string_to_std(modeName);
                decklink_free_string(modeName);
                display_mode->GetFrameRate(&frame_duration_, &frame_timescale_);

                // only names with 'i' in are interalaced as far as I can tell
                const bool interlaced = buf.find("i") != std::string::npos;

                // I've decided that support for interlaced modes is not useful!
                if (interlaced)
                    continue;

                const std::string resolution_string =
                    fmt::format("{} x {}", display_mode->GetWidth(), display_mode->GetHeight());
                std::string refresh_rate =
                    fmt::format("{:.3f}", double(frame_timescale_) / double(frame_duration_));
                // erase all but the last trailing zero
                while (refresh_rate.back() == '0' &&
                       refresh_rate.rfind(".0") != (refresh_rate.size() - 2)) {
                    refresh_rate.pop_back();
                }

                refresh_rate_per_output_resolution_[resolution_string].push_back(refresh_rate);
                display_modes_[std::make_pair(resolution_string, refresh_rate)] =
                    display_mode->GetDisplayMode();
            }
        }
    } catch (std::exception &e) {

        report_error(e.what());
    }

    if (display_mode_iterator) {
        display_mode_iterator->Release();
        display_mode_iterator = nullptr;
    }
}

std::vector<std::string>
DecklinkOutput::get_available_refresh_rates(const std::string &output_resolution) const {
    auto p = refresh_rate_per_output_resolution_.find(output_resolution);
    if (p != refresh_rate_per_output_resolution_.end()) {
        return p->second;
    }
    return std::vector<std::string>({"Bad Resolution"});
}

void DecklinkOutput::set_display_mode(
    const std::string &resolution,
    const std::string &refresh_rate,
    const BMDPixelFormat pix_format) {

    auto p = display_modes_.find(std::make_pair(resolution, refresh_rate));
    if (p == display_modes_.end()) {
        throw std::runtime_error(
            fmt::format("Failed to find a display mode for {} @ {}", resolution, refresh_rate));
    }
    current_pix_format_   = pix_format;
    current_display_mode_ = p->second;
}


bool DecklinkOutput::start_sdi_output() {

    bool bSuccess = false;
    bool video_enabled = false;
    bool audio_enabled = false;

    IDeckLinkDisplayModeIterator *display_mode_iterator = nullptr;
    IDeckLinkDisplayMode *display_mode                  = nullptr;

    try {

        // Get first avaliable video mode for Output
        if (decklink_output_interface_->GetDisplayModeIterator(&display_mode_iterator) ==
            S_OK) {
            while (display_mode_iterator->Next(&display_mode) == S_OK) {
                const auto release_mode =
                    qScopeGuard([display_mode] { display_mode->Release(); });
                if (display_mode->GetDisplayMode() == current_display_mode_) {

                    {
                        // get the name of the display mode, for display only
                        DECKLINK_STR modeName = nullptr;
                        display_mode->GetName(&modeName);
                        display_mode_name_ = decklink_string_to_std(modeName);
                        decklink_free_string(modeName);
                    }

                    report_status(
                        fmt::format(
                            "Starting Decklink output loop in mode {}.", display_mode_name_),
                        false);

                    frame_width_  = display_mode->GetWidth();
                    frame_height_ = display_mode->GetHeight();
                    display_mode->GetFrameRate(&frame_duration_, &frame_timescale_);

                    uiFPS = ((frame_timescale_ + (frame_duration_ - 1)) / frame_duration_);

                    if (decklink_output_interface_->EnableVideoOutput(
                            display_mode->GetDisplayMode(), bmdVideoOutputFlagDefault) !=
                        S_OK) {
                        throw std::runtime_error("EnableVideoOutput call failed.");
                    }
                    video_enabled = true;
                    break;
                }
            }
        }

        if (!video_enabled) {
            throw std::runtime_error("Failed to find display mode.");
        }

        uiTotalFrames = 0;

        // Set the audio output mode
        if (decklink_output_interface_->EnableAudioOutput(
                bmdAudioSampleRate48kHz,
                bmdAudioSampleType16bitInteger,
                2, // num channels
                bmdAudioOutputStreamTimestamped) != S_OK) {
            throw std::runtime_error("Failed to enable audio output.");
        }
        audio_enabled = true;

        set_preroll();

        samples_delivered_ = 0;

        if (decklink_output_interface_->BeginAudioPreroll() != S_OK) {
            throw std::runtime_error("Failed to pre-roll audio output.");
        }

        if (decklink_output_interface_->StartScheduledPlayback(0, 100, 1.0) != S_OK)
            throw std::runtime_error("Failed to start scheduled playback.");

        bSuccess = true;

    } catch (std::exception &e) {
        retire_playback();
        decklink_xstudio_plugin_->stop();
        if (video_enabled)
            decklink_output_interface_->DisableVideoOutput();
        if (audio_enabled)
            decklink_output_interface_->DisableAudioOutput();
        report_error(e.what());
    }

    if (display_mode_iterator) {
        display_mode_iterator->Release();
        display_mode_iterator = nullptr;
    }

    return bSuccess;
}

void DecklinkOutput::retire_playback() {
    {
        std::lock_guard lock(playback_mutex_);
        playback_frames_.clear();
        running_ = false;
    }
    // Drain a completion before calling driver functions that can wait for it.
    std::lock_guard drain(mutex_);
}

bool DecklinkOutput::stop_sdi_output(const std::string &error_message) {

    retire_playback();
    decklink_xstudio_plugin_->stop();

    if (!error_message.empty()) {
        report_error(error_message);
    } else {
        report_status("SDI Output Paused.", false);
    }

    spdlog::info("Stopping Decklink output loop. {}", error_message);

    decklink_output_interface_->StopScheduledPlayback(0, nullptr, 0);
    decklink_output_interface_->DisableVideoOutput();
    decklink_output_interface_->DisableAudioOutput();

    spdlog::info("Stopping Decklink output loop done. {}", error_message);

    return true;
}

void DecklinkOutput::StartStop() {
    if (output_enabled_) {
        bool failed;
        {
            std::lock_guard lock(playback_mutex_);
            failed = playback_frames_.empty();
        }
        stop_sdi_output();
        output_enabled_ = false;
        if (!failed)
            return;
    }
    output_enabled_ = start_sdi_output();
}

void DecklinkOutput::incoming_frame(const media_reader::ImageBufPtr &incoming) {

    // this is called from xstudio managed thread, which is independent of
    // the decklink output thread control
    if (!incoming)
        return;
    const auto &params = incoming->params();
    const auto format = params.find("pixel_format");
    if (format == params.end() || !format->is_number_integer() ||
        *format != int(ui::viewport::RGBA_16))
        return;

    const auto dims = incoming->image_size_in_pixels();
    if (dims.x <= 0 || dims.y <= 0 || !incoming->buffer() ||
        static_cast<size_t>(dims.x) * dims.y > incoming->size() / 8)
        return;

    auto metadata = hdr_metadata_;
    if (metadata.EOTF < 0) {
        const auto displays = params.find("output_displays");
        metadata.EOTF = 0;
        if (displays != params.end() && displays->is_array()) {
            bool first = true;
            for (const auto &display : *displays) {
                if (!display.is_string())
                    return;
                const auto name = utility::to_lower(display.get<std::string>());
                const bool pq = !hdr_display_match_.empty() &&
                                name.find(hdr_display_match_) != std::string::npos;
                const int eotf = pq ? 2 : 0;
                // One SDI signal cannot describe two different transfer functions.
                if (!first && eotf != metadata.EOTF)
                    return;
                first = false;
                metadata.EOTF = eotf;
            }
        }
    }
    std::lock_guard lock(frames_mutex_);
    if (current_frame_.get() == incoming.get())
        return;
    current_frame_ = incoming;
    current_frame_metadata_ = metadata;
}

namespace {
// void multithreadMemCopy(void *_dst, void *_src, size_t buf_size, const int n_threads) {

//     // Note: my instinct tells me that spawning threads for
//     // every copy operation (which might happen 60 times a second)
//     // is not efficient but it seems that having a threadpool doesn't
//     // make any real difference, the overhead of thread creation
//     // is tiny.
//     std::vector<std::thread> memcpy_threads;
//     size_t step = ((buf_size / n_threads) / 4096) * 4096;

//     uint8_t *dst = (uint8_t *)_dst;
//     uint8_t *src = (uint8_t *)_src;

//     for (int i = 0; i < n_threads; ++i) {
//         memcpy_threads.emplace_back(memcpy, dst, src, std::min(buf_size, step));
//         dst += step;
//         src += step;
//         buf_size -= step;
//     }

//     // ensure any threads still running to copy data to this texture are done
//     for (auto &t : memcpy_threads) {
//         if (t.joinable())
//             t.join();
//     }
// }

} // namespace

#define CHECK_BIT(var, pos) ((var) & (1 << (pos)))

void DecklinkOutput::report_status(
    const std::string &status_message, const bool sdi_output_is_active) {

    utility::JsonStore j;
    j["status_message"]       = status_message;
    j["sdi_output_is_active"] = sdi_output_is_active;
    j["error_state"]          = false;
    decklink_xstudio_plugin_->send_status(j);
}

void DecklinkOutput::report_error(const std::string &status_message) {

    utility::JsonStore j;
    j["status_message"]       = status_message;
    j["sdi_output_is_active"] = false;
    j["error_state"]          = true;
    decklink_xstudio_plugin_->send_status(j);
}

void DecklinkOutput::fill_decklink_video_frame(IDeckLinkVideoFrame *decklink_video_frame) {

    std::lock_guard completion(mutex_);
    {
        std::lock_guard lock(playback_mutex_);
        if (!playback_frames_.count(decklink_video_frame))
            return;
    }

    // this function (fill_decklink_video_frame) is called by the Decklink API at a steady beat
    // matching the refresh rate of the SDI output. We can therefore use it to tell our
    // offscreen viewport to render a new frame ready for the subsequent call to this function.
    // Remember The frame rendered by xstduio is delivered to us via the incoming_frame callback
    // and, as long as xstudio is able to render the video frame in somthing less than the
    // refresh period for the SDI output, it should have been delivered before we re-enter this
    // function.
    //
    // The time value passed into this request is our best estimate of when the frame that we
    // are requesting will actually be put on the screen.
    decklink_xstudio_plugin_->request_video_frame(utility::clock::now());


    // We also need to make this crucial call to tell xstudio's offscreen viewport when the
    // last video frame was put on screen. It uses the regular beat of these calls to work
    // out the refresh rate of the video output and therefore do an accurate 'pulldown' when
    // evaluating the playhead position for the next frame to go on screen.
    // In the case of the Decklink, we know that this function (fill_decklink_video_frame) is
    // being called with a beat matching the SDI refresh (as long as our code immediately below
    // completes well inside/ that period)
    decklink_xstudio_plugin_->video_frame_consumed(utility::clock::now());

    // static auto tp = utility::clock::now();
    // auto tp1       = utility::clock::now();
    // tp             = tp1;

    media_reader::ImageBufPtr the_frame;
    HDRMetadata metadata;
    {
        std::lock_guard lock(frames_mutex_);
        the_frame = current_frame_;
        metadata = current_frame_metadata_;
    }

    if (the_frame && the_frame->image_size_in_pixels().x == decklink_video_frame->GetWidth() &&
        the_frame->image_size_in_pixels().y == decklink_video_frame->GetHeight()) try {
        IDeckLinkVideoBuffer *video_buffer = nullptr;
        if (decklink_video_frame->QueryInterface(
                IID_IDeckLinkVideoBuffer, (void **)&video_buffer) != S_OK || !video_buffer)
            throw std::runtime_error("Failed to get video buffer");
        const auto release_buffer = qScopeGuard([video_buffer] { video_buffer->Release(); });

        {
            HRESULT sa_hr = video_buffer->StartAccess(bmdBufferAccessReadAndWrite);
            if (sa_hr != S_OK)
                throw std::runtime_error("Failed to access video buffer");
            const auto end_access = qScopeGuard([video_buffer] {
                video_buffer->EndAccess(bmdBufferAccessReadAndWrite);
            });

            void *pFrame  = nullptr;
            HRESULT gb_hr = video_buffer->GetBytes((void **)&pFrame);
            int num_pix =
                decklink_video_frame->GetWidth() * decklink_video_frame->GetHeight();
            void *src_buf = the_frame->buffer();

            // Validate pointers and ensure source buffer is large enough
            // for num_pix RGBA_16 pixels (8 bytes each)
            if (gb_hr != S_OK || !pFrame || !src_buf) {
                throw std::runtime_error(
                    fmt::format(
                        "Decklink: null buffer in fill_decklink_video_frame "
                        "(pFrame={}, src_buf={}, num_pix={}, StartAccess=0x{:x}, "
                        "GetBytes=0x{:x})",
                        pFrame,
                        src_buf,
                        num_pix,
                        (unsigned long)sa_hr,
                        (unsigned long)gb_hr));
            } else if (the_frame->size() < (size_t)num_pix * 8) {
                throw std::runtime_error(
                    fmt::format(
                        "Decklink: source buffer too small "
                        "(size={}, need={}, frame={}x{}, src_format=RGBA_16)",
                        the_frame->size(),
                        (size_t)num_pix * 8,
                        decklink_video_frame->GetWidth(),
                        decklink_video_frame->GetHeight()));
            } else if (decklink_video_frame->GetPixelFormat() == bmdFormat10BitRGB) {

                // TimeLogger l("RGBA16_to_10bitRGB");
                pixel_swizzler_.copy_frame_buffer_10bit<RGBA16_to_10bitRGB>(
                    pFrame, src_buf, num_pix);

            } else if (decklink_video_frame->GetPixelFormat() == bmdFormat10BitRGBXLE) {

                // TimeLogger l("RGBA16_to_10bitRGBXLE");
                pixel_swizzler_.copy_frame_buffer_10bit<RGBA16_to_10bitRGBXLE>(
                    pFrame, src_buf, num_pix);

            } else if (decklink_video_frame->GetPixelFormat() == bmdFormat10BitRGBX) {

                // TimeLogger l("RGBA16_to_10bitRGBX");
                pixel_swizzler_.copy_frame_buffer_10bit<RGBA16_to_10bitRGBX>(
                    pFrame, src_buf, num_pix);

            } else if (decklink_video_frame->GetPixelFormat() == bmdFormat12BitRGB) {

                // TimeLogger l("RGBA16_to_12bitRGB");
                pixel_swizzler_.copy_frame_buffer_12bit<RGBA16_to_12bitRGB>(
                    pFrame, src_buf, num_pix);

            } else if (decklink_video_frame->GetPixelFormat() == bmdFormat12BitRGBLE) {

                // TimeLogger l("RGBA16_to_12bitRGBLE");
                pixel_swizzler_.copy_frame_buffer_12bit<RGBA16_to_12bitRGBLE>(
                    pFrame, src_buf, num_pix);

            } else {

                // here we do our own conversion from 16 bit RGBA to 12 bit RGB
                // TimeLogger l("RGBA16_to_12bitRGBLE");
                make_intermediate_frame();

                IDeckLinkVideoBuffer *intermediate_video_buffer = nullptr;
                auto r = intermediate_frame_->QueryInterface(
                    IID_IDeckLinkVideoBuffer, (void **)&intermediate_video_buffer);
                if (r != S_OK || !intermediate_video_buffer) {
                    throw std::runtime_error("Failed to get conversion video buffer");
                }

                const auto release_buffer = qScopeGuard(
                    [intermediate_video_buffer] { intermediate_video_buffer->Release(); });

                r = intermediate_video_buffer->StartAccess(bmdBufferAccessWrite);
                if (r != S_OK) {
                    throw std::runtime_error(
                        "Could not access the video frame byte buffer");
                }

                {
                    const auto end_access = qScopeGuard([intermediate_video_buffer] {
                        intermediate_video_buffer->EndAccess(bmdBufferAccessWrite);
                    });
                    void *pFrame2 = nullptr;

                    r = intermediate_video_buffer->GetBytes((void **)&pFrame2);
                    if (r != S_OK || !pFrame2) {
                        throw std::runtime_error(
                            "Conversion video buffer has no bytes pointer");
                    }
                    pixel_swizzler_.copy_frame_buffer_12bit<RGBA16_to_12bitRGBLE>(
                        pFrame2, src_buf, num_pix);
                }

                // Now we use Decklink's conversion to convert from our intermediate 12
                // bit RGB frame to the desired output format (e.g. 10 bit YUV)
                r = frame_converter_->ConvertFrame(
                    intermediate_frame_, decklink_video_frame);
                if (r != S_OK) {
                    throw std::runtime_error("Failed to convert frame");
                }
            }

        }

        IDeckLinkMutableVideoFrame *mutable_video_buffer = nullptr;
        auto r                                           = decklink_video_frame->QueryInterface(
            IID_IDeckLinkMutableVideoFrame, (void **)&mutable_video_buffer);
        if (r != S_OK || !mutable_video_buffer) {
            throw std::runtime_error("Failed to get mutable video buffer");
        }
        const auto release_frame =
            qScopeGuard([mutable_video_buffer] { mutable_video_buffer->Release(); });
        update_frame_metadata(mutable_video_buffer, metadata);
    } catch (const std::exception &e) {
        // Drop this frame's content, not the output: schedule the frame anyway.
        log_fill_error(e.what());
    }

    // The driver pins every frame for DMA as it is scheduled, which needs a small
    // contiguous kernel allocation. When memory is fragmented (heavy caching while
    // jumping between sequences) that can fail for a moment: the kernel logs
    // "page allocation failure: order:4" in blackmagic_io. One failure used to stop
    // the output for good, so retry a few times, moving the frame one output slot
    // later each time (a dropped frame), and only stop when every attempt fails.
    constexpr int schedule_attempts = 5;
    int attempts                    = 0;
    bool scheduled                  = false;
    while (!scheduled && attempts < schedule_attempts) {
        if (attempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            uiTotalFrames++;
        }
        {
            std::lock_guard lock(playback_mutex_);
            if (!playback_frames_.count(decklink_video_frame))
                return;
        }
        attempts++;
        scheduled = decklink_output_interface_->ScheduleVideoFrame(
                        decklink_video_frame,
                        (uiTotalFrames * frame_duration_),
                        frame_duration_,
                        frame_timescale_) == S_OK;
    }

    std::lock_guard state(playback_mutex_);
    if (!playback_frames_.count(decklink_video_frame))
        return;
    if (!scheduled)
        throw std::runtime_error(
            fmt::format("Failed to schedule video frame ({} attempts).", schedule_attempts));

    if (attempts > 1)
        spdlog::warn(
            "Decklink: frame scheduled after {} attempts ({} frame(s) dropped).",
            attempts,
            attempts - 1);

    if (!running_) {
        running_ = true;
        report_status(fmt::format("Running in mode {}.", display_mode_name_), running_);
        decklink_xstudio_plugin_->start(frameWidth(), frameHeight());
    }
    uiTotalFrames++;
}

void DecklinkOutput::log_fill_error(const char *message) {
    if (last_fill_error_ != message || ++fill_error_count_ == 120) {
        spdlog::warn("Decklink: frame not filled: {}", message);
        last_fill_error_  = message;
        fill_error_count_ = 0;
    }
}

void DecklinkOutput::completion_failed(IDeckLinkVideoFrame *frame, const char *message) noexcept {
    std::lock_guard lock(playback_mutex_);
    if (playback_frames_.count(frame)) {
        playback_frames_.clear();
        running_ = false;
        try {
            decklink_xstudio_plugin_->stop();
            report_error(message);
        } catch (...) {
            // The driver still receives E_FAIL if status delivery fails.
        }
    }
}

void DecklinkOutput::update_frame_metadata(
    IDeckLinkMutableVideoFrame *mutableFrame, const HDRMetadata &metadata) {

    if (metadata.EOTF == 0) {
        // SDR Mode - we don't need to set any metadata, but we do need to make sure to clear
        // the HDR flag if it was set by a previous HDR frame
        if (mutableFrame->SetFlags(mutableFrame->GetFlags() & ~bmdFrameContainsHDRMetadata) !=
            S_OK)
            throw std::runtime_error("Failed to clear HDR metadata flag");
        return;
    }

    IDeckLinkVideoFrameMutableMetadataExtensions *frameMeta = nullptr;
    if (mutableFrame->QueryInterface(
            IID_IDeckLinkVideoFrameMutableMetadataExtensions, (void **)&frameMeta) != S_OK ||
        !frameMeta) {
        throw std::runtime_error(
            "Failed to get mutable metadata extensions for HDR metadata update.");
    }
    const auto release = qScopeGuard([frameMeta] { frameMeta->Release(); });
    const auto set_int = [frameMeta](BMDDeckLinkFrameMetadataID id, int64_t value) {
        if (frameMeta->SetInt(id, value) != S_OK)
            throw std::runtime_error("Failed to set integer HDR metadata");
    };
    const auto set_float = [frameMeta](BMDDeckLinkFrameMetadataID id, double value) {
        if (frameMeta->SetFloat(id, value) != S_OK)
            throw std::runtime_error("Failed to set floating point HDR metadata");
    };

    set_int(bmdDeckLinkFrameMetadataColorspace, metadata.colourspace_);
    set_int(bmdDeckLinkFrameMetadataHDRElectroOpticalTransferFunc, metadata.EOTF);
    set_float(
        bmdDeckLinkFrameMetadataHDRDisplayPrimariesRedX, metadata.referencePrimaries[0]);
    set_float(
        bmdDeckLinkFrameMetadataHDRDisplayPrimariesRedY, metadata.referencePrimaries[1]);
    set_float(
        bmdDeckLinkFrameMetadataHDRDisplayPrimariesGreenX, metadata.referencePrimaries[2]);
    set_float(
        bmdDeckLinkFrameMetadataHDRDisplayPrimariesGreenY, metadata.referencePrimaries[3]);
    set_float(
        bmdDeckLinkFrameMetadataHDRDisplayPrimariesBlueX, metadata.referencePrimaries[4]);
    set_float(
        bmdDeckLinkFrameMetadataHDRDisplayPrimariesBlueY, metadata.referencePrimaries[5]);
    set_float(
        bmdDeckLinkFrameMetadataHDRWhitePointX, metadata.referencePrimaries[6]);
    set_float(
        bmdDeckLinkFrameMetadataHDRWhitePointY, metadata.referencePrimaries[7]);
    set_float(
        bmdDeckLinkFrameMetadataHDRMaxDisplayMasteringLuminance,
        metadata.max_mastering_luminance);
    set_float(
        bmdDeckLinkFrameMetadataHDRMinDisplayMasteringLuminance,
        metadata.min_mastering_luminance);
    set_float(
        bmdDeckLinkFrameMetadataHDRMaximumContentLightLevel,
        metadata.max_content_light_level);
    set_float(
        bmdDeckLinkFrameMetadataHDRMaximumFrameAverageLightLevel,
        metadata.max_frame_average_light_level);
    if (mutableFrame->SetFlags(mutableFrame->GetFlags() | bmdFrameContainsHDRMetadata) != S_OK)
        throw std::runtime_error("Failed to set HDR metadata flag");
}

void DecklinkOutput::receive_samples_from_xstudio(int16_t *samples, unsigned long num_samps) {
    // note this method is called by the xstudio audio output thread in a loop
    // that streams chunks of samples to an audio output device (i.e. this class)
    // The xstudio audio output actor expects us to return from here only when the
    // samples have been 'consumed'.
    {
        // lock mutex and immediately copy our samples to the buffer ready to
        // send to Decklink
        std::unique_lock lk2(audio_samples_buf_mutex_);
        const size_t buf_size = audio_samples_buffer_.size();
        audio_samples_buffer_.resize(buf_size + num_samps);
        memcpy(audio_samples_buffer_.data() + buf_size, samples, num_samps * sizeof(int16_t));
    }

    // now WAIT until the samples have been played (RenderAudioSamples is called
    // from a Decklink driver thread - we only want to return from THIS function
    // when Decklink needs a top-up of audio samples)
    std::unique_lock lk(audio_samples_cv_mutex_);
    audio_samples_cv_.wait(lk, [=] { return fetch_more_samples_from_xstudio_; });
    fetch_more_samples_from_xstudio_ = false;
}

long DecklinkOutput::num_samples_in_buffer() {

    // note this method is called by the xstudio audio output thread
    // Have to assume that GetBufferedAudioSampleFrameCount is not thread safe. BMD SDK
    // does not tell us otherwise
    std::unique_lock lk0(bmd_mutex_);
    uint32_t prerollAudioSampleCount;
    if (decklink_output_interface_->GetBufferedAudioSampleFrameCount(
            &prerollAudioSampleCount) == S_OK) {
        return (long)prerollAudioSampleCount - (audio_sync_delay_milliseconds_ * 48000) / 1000;
    }
    return 0;
}

// Note, I have not yet understood the significance of the preroll flag
void DecklinkOutput::copy_audio_samples_to_decklink_buffer(const bool /*preroll*/) {

    std::unique_lock lk0(bmd_mutex_);

    // How many samples are sitting on the SDI card ready to be played?
    uint32_t prerollAudioSampleCount;
    if (decklink_output_interface_->GetBufferedAudioSampleFrameCount(
            &prerollAudioSampleCount) == S_OK) {
        if (prerollAudioSampleCount > samples_water_level_) {
            // plenty of samples already in the bmd buffer ready to be played,
            // let's do nothing here
            return;
        } else {
            // We need to top-up the samples in the buffer.

            // the xstudio audio output thread is probably waiting in
            // receive_samples_from_xstudio ... because the number of samples
            // in the BMD buffer is below our target 'water_level' we now
            // release the lock in 'receive_samples_from_xstudio' so that the
            // xstudio audio sample streaming loop can continue and fetch
            // more samples to give to us
            {
                std::lock_guard m(audio_samples_cv_mutex_);
                fetch_more_samples_from_xstudio_ = true;
            }
            audio_samples_cv_.notify_one();
        }
    }

    std::unique_lock lk(audio_samples_buf_mutex_);

    if (audio_samples_buffer_.empty()) {
        // 512 samples of silence to start filling buffer in the absence
        // of audio samples streaming from xstudio
        audio_samples_buffer_.resize(4096);
        memset(
            audio_samples_buffer_.data(), 0, audio_samples_buffer_.size() * sizeof(uint16_t));
    }

    if (decklink_output_interface_->ScheduleAudioSamples(
            audio_samples_buffer_.data(),
            audio_samples_buffer_.size() / 2,
            samples_delivered_,
            bmdAudioSampleRate48kHz,
            nullptr) != S_OK) {
        throw std::runtime_error("Failed to shedule audio out.");
    }

    samples_delivered_ += audio_samples_buffer_.size() / 2;
    audio_samples_buffer_.clear();
}

////////////////////////////////////////////
// Render Delegate Class
////////////////////////////////////////////
AVOutputCallback::AVOutputCallback(DecklinkOutput *pOwner) { owner_ = pOwner; }

HRESULT AVOutputCallback::QueryInterface(REFIID /*iid*/, LPVOID *ppv) {
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG AVOutputCallback::AddRef() {
    int oldValue;

    oldValue = ref_count_.fetchAndAddAcquire(1);
    return (ULONG)(oldValue + 1);
}

ULONG AVOutputCallback::Release() {
    int oldValue;

    oldValue = ref_count_.fetchAndAddAcquire(-1);
    if (oldValue == 1) {
        delete this;
    }

    return (ULONG)(oldValue - 1);
}

HRESULT AVOutputCallback::ScheduledFrameCompleted(
    IDeckLinkVideoFrame *completedFrame, BMDOutputFrameCompletionResult result) {
    try {
        if (result != bmdOutputFrameFlushed)
            owner_->fill_decklink_video_frame(completedFrame);
    } catch (const std::exception &e) {
        owner_->completion_failed(completedFrame, e.what());
        return E_FAIL;
    } catch (...) {
        owner_->completion_failed(completedFrame, "DeckLink video completion failed.");
        return E_FAIL;
    }
    return S_OK;
}

HRESULT AVOutputCallback::ScheduledPlaybackHasStopped() { return S_OK; }

HRESULT AVOutputCallback::RenderAudioSamples(BOOL preroll) {
    // decklink driver is calling this at regular intervals. There may be
    // plenty of samples in the buffer for it to render, we check that in
    // our own function
    owner_->copy_audio_samples_to_decklink_buffer(preroll);
    return S_OK;
}
