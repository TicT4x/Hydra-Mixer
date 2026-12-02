#include "Soundboard.h"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>

#pragma comment (lib, "mfplat.lib")
#pragma comment (lib, "mfreadwrite.lib")
#pragma comment (lib, "mfuuid.lib")

namespace hydra
{
namespace sb
{
namespace
{
/** One biquad in double (K-weighting). */
struct Biquad
{
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    double run (double x) noexcept
    {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

/** The two stages of BS.1770's K-weighting for any rate (the design behind the 48 kHz coefficients of the
    standard: a high shelf of +4 dB around 1.7 kHz and a high pass at 38 Hz). */
void kWeighting (double rate, Biquad& shelf, Biquad& hp)
{
    {
        const double G = 3.999843853973347, fc = 1681.974450955533, Q = 0.7071752369554196;
        const double K = std::tan (juce::MathConstants<double>::pi * fc / rate);
        const double Vh = std::pow (10.0, G / 20.0), Vb = std::pow (Vh, 0.4996667741545416);
        const double a0 = 1.0 + K / Q + K * K;
        shelf.b0 = (Vh + Vb * K / Q + K * K) / a0;
        shelf.b1 = 2.0 * (K * K - Vh) / a0;
        shelf.b2 = (Vh - Vb * K / Q + K * K) / a0;
        shelf.a1 = 2.0 * (K * K - 1.0) / a0;
        shelf.a2 = (1.0 - K / Q + K * K) / a0;
    }
    {
        const double fc = 38.13547087602444, Q = 0.5003270373238773;
        const double K = std::tan (juce::MathConstants<double>::pi * fc / rate);
        const double a0 = 1.0 + K / Q + K * K;
        hp.b0 = 1.0; hp.b1 = -2.0; hp.b2 = 1.0;
        hp.a1 = 2.0 * (K * K - 1.0) / a0;
        hp.a2 = (1.0 - K / Q + K * K) / a0;
    }
}

/** Kaiser-windowed sinc resampling of a whole signal (offline, on the loader thread). */
std::vector<float> resample (const std::vector<float>& in, double fromRate, double toRate)
{
    if (in.empty() || fromRate == toRate) return in;
    const double ratio = fromRate / toRate;                   // input samples per output sample
    const double cutoff = 0.95 * juce::jmin (1.0, 1.0 / ratio);
    const int half = (int) std::ceil (24.0 / cutoff);         // taps on each side
    const int outLen = (int) std::floor ((double) in.size() / ratio);
    std::vector<float> out ((size_t) juce::jmax (0, outLen));
    const double beta = 8.6;
    auto bessel = [] (double x)
    {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 30; ++k) { term *= (x / (2.0 * k)) * (x / (2.0 * k)); sum += term; }
        return sum;
    };
    const double i0b = bessel (beta);
    // The window is tabulated finely; the sinc is computed directly.
    constexpr int kTable = 4096;
    std::vector<double> win (kTable + 1);
    for (int k = 0; k <= kTable; ++k)
    {
        const double t = (double) k / kTable;   // 0..1 = centre..edge
        win[(size_t) k] = bessel (beta * std::sqrt (juce::jmax (0.0, 1.0 - t * t))) / i0b;
    }
    const int n = (int) in.size();
    for (int i = 0; i < outLen; ++i)
    {
        const double centre = i * ratio;
        const int c = (int) std::floor (centre);
        double acc = 0.0;
        for (int k = c - half + 1; k <= c + half; ++k)
        {
            if (k < 0 || k >= n) continue;
            const double d = centre - k;
            const double t = std::abs (d) / half;
            if (t >= 1.0) continue;
            const double x = juce::MathConstants<double>::pi * d * cutoff;
            const double s = std::abs (x) < 1.0e-9 ? 1.0 : std::sin (x) / x;
            acc += in[(size_t) k] * s * cutoff * win[(size_t) (t * kTable)];
        }
        out[(size_t) i] = (float) acc;
    }
    return out;
}

/** Windows Media Foundation: whatever Windows itself can play (M4A / AAC, MP4, WMA, MP3, ...). */
bool decodeMediaFoundation (const juce::File& f, std::vector<float>& l, std::vector<float>& r, double& rate, int& channels,
                            juce::String& error)
{
    using Microsoft::WRL::ComPtr;
    const HRESULT co = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
    struct CoUninit { bool on; ~CoUninit() { if (on) CoUninitialize(); } } coGuard { SUCCEEDED (co) };
    if (FAILED (MFStartup (MF_VERSION, MFSTARTUP_LITE))) { error = "Media Foundation is not available"; return false; }
    struct MfShutdown { ~MfShutdown() { MFShutdown(); } } mfGuard;

    ComPtr<IMFSourceReader> reader;
    if (FAILED (MFCreateSourceReaderFromURL (f.getFullPathName().toWideCharPointer(), nullptr, &reader)))
    {
        error = "this format cannot be read";
        return false;
    }
    const DWORD audio = (DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM;
    reader->SetStreamSelection ((DWORD) MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection (audio, TRUE);
    ComPtr<IMFMediaType> want;
    MFCreateMediaType (&want);
    want->SetGUID (MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    want->SetGUID (MF_MT_SUBTYPE, MFAudioFormat_Float);
    if (FAILED (reader->SetCurrentMediaType (audio, nullptr, want.Get()))) { error = "no audio in the file"; return false; }
    ComPtr<IMFMediaType> got;
    if (FAILED (reader->GetCurrentMediaType (audio, &got))) { error = "no audio in the file"; return false; }
    UINT32 ch = 0, sr = 0;
    got->GetUINT32 (MF_MT_AUDIO_NUM_CHANNELS, &ch);
    got->GetUINT32 (MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
    if (ch == 0 || sr == 0) { error = "no audio in the file"; return false; }
    channels = (int) ch;
    rate = (double) sr;
    const size_t maxFrames = (size_t) (kMaxSeconds * sr);
    for (;;)
    {
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        if (FAILED (reader->ReadSample (audio, 0, nullptr, &flags, nullptr, &sample))) { error = "the file is damaged"; return false; }
        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) break;
        if (sample == nullptr) continue;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED (sample->ConvertToContiguousBuffer (&buf))) continue;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED (buf->Lock (&data, nullptr, &len))) continue;
        const auto* p = reinterpret_cast<const float*> (data);
        const size_t frames = len / (sizeof (float) * ch);
        for (size_t i = 0; i < frames; ++i)
        {
            l.push_back (p[i * ch]);
            r.push_back (p[i * ch + (ch > 1 ? 1 : 0)]);
        }
        buf->Unlock();
        if (l.size() > maxFrames) { error = "longer than 10 minutes"; return false; }
    }
    if (l.empty()) { error = "no audio in the file"; return false; }
    return true;
}

bool decodeJuce (const juce::File& f, std::vector<float>& l, std::vector<float>& r, double& rate, int& channels, juce::String& error)
{
    juce::AudioFormatManager fm;
    fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader (fm.createReaderFor (f));
    if (reader == nullptr) return false;
    if (reader->sampleRate <= 0.0 || reader->lengthInSamples <= 0) return false;
    if ((double) reader->lengthInSamples / reader->sampleRate > kMaxSeconds) { error = "longer than 10 minutes"; return false; }
    rate = reader->sampleRate;
    channels = (int) reader->numChannels;
    const auto len = (int) reader->lengthInSamples;
    juce::AudioBuffer<float> buf (juce::jmax (1, juce::jmin (2, channels)), len);
    if (! reader->read (&buf, 0, len, 0, true, channels > 1)) return false;
    l.assign (buf.getReadPointer (0), buf.getReadPointer (0) + len);
    const float* rp = buf.getReadPointer (buf.getNumChannels() > 1 ? 1 : 0);
    r.assign (rp, rp + len);
    return true;
}
} // namespace

float integratedLoudness (const float* l, const float* r, int n, double rate)
{
    if (n <= 0 || rate <= 0.0) return -100.0f;
    Biquad sl, hl, sr, hr;
    kWeighting (rate, sl, hl);
    kWeighting (rate, sr, hr);
    // Squared K-weighted signal summed over 100 ms steps; a 400 ms block = 4 steps.
    const int step = juce::jmax (1, (int) std::round (rate * 0.1));
    std::vector<double> steps;
    steps.reserve ((size_t) (n / step + 1));
    double acc = 0.0;
    int inStep = 0;
    for (int i = 0; i < n; ++i)
    {
        const double a = hl.run (sl.run (l[i])), b = hr.run (sr.run (r[i]));
        acc += a * a + b * b;
        if (++inStep == step) { steps.push_back (acc); acc = 0.0; inStep = 0; }
    }
    auto lufsOf = [] (double z) { return z > 0.0 ? -0.691 + 10.0 * std::log10 (z) : -200.0; };
    if (steps.size() < 4)   // shorter than one block: the whole signal
    {
        double z = acc;
        for (auto s : steps) z += s;
        return (float) juce::jmax (-100.0, lufsOf (z / n));
    }
    std::vector<double> blocks;
    for (size_t k = 0; k + 4 <= steps.size(); ++k)
        blocks.push_back ((steps[k] + steps[k + 1] + steps[k + 2] + steps[k + 3]) / (4.0 * step));
    double sum = 0.0;
    int count = 0;
    for (auto z : blocks) if (lufsOf (z) > -70.0) { sum += z; ++count; }
    if (count == 0) return -100.0f;
    const double relGate = lufsOf (sum / count) - 10.0;
    sum = 0.0; count = 0;
    for (auto z : blocks) if (lufsOf (z) > -70.0 && lufsOf (z) > relGate) { sum += z; ++count; }
    return count > 0 ? (float) lufsOf (sum / count) : -100.0f;
}

void findSound (const Sample& s, double& start, double& end)
{
    start = 0.0;
    end = s.rate > 0.0 ? s.length / s.rate : 0.0;
    if (s.length == 0 || s.rate <= 0.0) return;
    float peak = 0.0f;
    for (int i = 0; i < s.length; ++i) peak = juce::jmax (peak, std::abs (s.l[(size_t) i]), std::abs (s.r[(size_t) i]));
    if (peak <= 0.0f) return;
    const float thr = juce::jmax (std::pow (10.0f, -60.0f / 20.0f), peak * std::pow (10.0f, -45.0f / 20.0f));
    auto loud = [&] (int i) { return std::abs (s.l[(size_t) i]) > thr || std::abs (s.r[(size_t) i]) > thr; };
    int a = 0, b = s.length - 1;
    while (a < s.length && ! loud (a)) ++a;
    while (b > a && ! loud (b)) --b;
    if (a >= s.length) return;
    start = juce::jmax (0.0, a / s.rate - 0.005);
    end = juce::jmin ((double) s.length / s.rate, (b + 1) / s.rate + 0.08);
}

float autoGainDb (const Analysis& a) noexcept
{
    if (a.lufs <= -70.0f || a.peakDb <= -100.0f) return 0.0f;
    return juce::jmin (kTargetLufs - a.lufs, kCeilingDb - a.peakDb);
}

bool decode (const juce::File& f, double rate, Sample& out, Analysis& info, juce::String& error)
{
    if (! f.existsAsFile()) { error = "file not found"; return false; }
    std::vector<float> l, r;
    double fileRate = 0.0;
    int channels = 0;
    error.clear();
    if (! decodeJuce (f, l, r, fileRate, channels, error))
    {
        if (error.isNotEmpty()) return false;
        l.clear(); r.clear();
        if (! decodeMediaFoundation (f, l, r, fileRate, channels, error)) return false;
    }
    info.fileRate = fileRate;
    info.channels = channels;
    info.seconds = (double) l.size() / fileRate;
    out.l = resample (l, fileRate, rate);
    out.r = channels > 1 ? resample (r, fileRate, rate) : out.l;
    out.length = (int) juce::jmin (out.l.size(), out.r.size());
    out.rate = rate;
    float peak = 0.0f;
    for (int i = 0; i < out.length; ++i) peak = juce::jmax (peak, std::abs (out.l[(size_t) i]), std::abs (out.r[(size_t) i]));
    info.peakDb = peak > 0.0f ? gainToDb (peak) : -100.0f;
    info.lufs = integratedLoudness (out.l.data(), out.r.data(), out.length, rate);
    if (out.length == 0) { error = "no audio in the file"; return false; }
    findSound (out, info.soundStart, info.soundEnd);
    return true;
}

juce::String fileWildcard()
{
    return "*.wav;*.wave;*.mp3;*.flac;*.ogg;*.oga;*.aif;*.aiff;*.aifc;*.m4a;*.aac;*.mp4;*.wma;*.opus;*.caf;*.3gp;*.webm";
}

bool isAudioFile (const juce::File& f)
{
    return f.hasFileExtension (fileWildcard().removeCharacters ("*"));
}
} // namespace sb

//==============================================================================
struct Soundboard::Worker
{
    juce::ThreadPool pool { juce::ThreadPoolOptions{}.withThreadName ("Soundboard loader").withNumberOfThreads (1) };
};

Soundboard::Soundboard() : worker (std::make_unique<Worker>())
{
    mixL.assign ((size_t) kMaxBlock, 0.0f);
    mixR.assign ((size_t) kMaxBlock, 0.0f);
    tmpL.assign ((size_t) kMaxBlock, 0.0f);
    tmpR.assign ((size_t) kMaxBlock, 0.0f);
    for (auto& p : shownPad) p.store (-1);
    for (int k = 0; k < kSbPages; ++k) pageNames[(size_t) k] = "Page " + juce::String (k + 1);
}

Soundboard::~Soundboard()
{
    alive->store (false);
    worker->pool.removeAllJobs (true, 10000);
    worker.reset();
}

void Soundboard::createParams (ParamRegistry& params)
{
    juce::NormalisableRange<float> fader (-60.0f, 12.0f, 0.1f);
    fader.setSkewForCentre (-15.0f);
    for (int p = 0; p < kSbPads; ++p)
    {
        const juce::String id = "sb." + juce::String (p + 1) + ".", name = "Soundboard Pad " + juce::String (p + 1);
        play[(size_t) p] = &params.addToggle (id + "play", name);
        play[(size_t) p]->persistent = false;
        gain[(size_t) p] = &params.add (id + "gain", name + " Level", ParamType::Continuous, fader, 0.0f, " dB");
        autoLevel[(size_t) p] = &params.addToggle (id + "auto", name + " Auto Level", true);
        press[(size_t) p] = &params.addChoice (id + "press", name + " On Press", { "Default", "Play / stop", "Restart", "Overlap" }, 0);
        seenPlay[(size_t) p] = play[(size_t) p]->getVersion();
    }
    level = &params.add ("sb.level", "Soundboard Volume", ParamType::Continuous, fader, 0.0f, " dB");
    pressMode = &params.addChoice ("sb.press", "Soundboard On Press", { "Play / stop", "Restart", "Overlap" }, 0);
    target = &params.addChoice ("sb.target", "Soundboard Plays On", { "Outputs", "Input channel" }, 0);
    stop = &params.addToggle ("sb.stop", "Soundboard Stop All");
    stop->persistent = false;
    seenStop = stop->getVersion();
    for (int b = 0; b < kMaxBuses; ++b)
        out[(size_t) b] = &params.addToggle ("sb.out." + busCode (b), "Soundboard -> " + busLabel (b), b == 0 || b == virtBusIndex (0));
}

juce::String Soundboard::defaultName (int pad) const
{
    const auto& p = pads[(size_t) pad];
    return p.name.isNotEmpty() ? p.name : p.file.getFileNameWithoutExtension();
}

//==============================================================================
// Message thread
void Soundboard::setFile (int pad, const juce::File& f)
{
    auto& p = pads[(size_t) pad];
    if (p.name.isEmpty() || p.name == p.file.getFileNameWithoutExtension()) p.name = f.getFileNameWithoutExtension();
    p.trimIn = p.trimOut = -1.0;   // a new sound: its own silence is cut away
    juce::File dest = f;
    copyFrom[(size_t) pad] = juce::File();
    if (! inLibrary (f))
    {
        library.createDirectory();
        // The same file added before (same name and size): that copy is used again.
        dest = library.getChildFile (f.getFileName());
        if (! (dest.existsAsFile() && dest.getSize() == f.getSize()))
        {
            dest = library.getNonexistentChildFile (f.getFileNameWithoutExtension(), f.getFileExtension(), false);
            dest.create();   // reserves the name (another pad added right after must not take it); the loader copies over it
            copyFrom[(size_t) pad] = f;
        }
    }
    p.file = dest;
    load (pad);
    touched();
}

namespace
{
/** f copied into dir (same name and size there: that copy), the copy; f itself if that fails. */
juce::File copyInto (const juce::File& dir, const juce::File& f)
{
    dir.createDirectory();
    auto dest = dir.getChildFile (f.getFileName());
    if (dest.existsAsFile() && dest.getSize() == f.getSize()) return dest;
    dest = dir.getNonexistentChildFile (f.getFileNameWithoutExtension(), f.getFileExtension(), false);
    return f.copyFileTo (dest) ? dest : f;
}
} // namespace

void Soundboard::setImage (int pad, const juce::File& f)
{
    auto& p = pads[(size_t) pad];
    p.image = f == juce::File() || inLibrary (f) ? f : copyInto (library.getChildFile ("Images"), f);
    touched();
}

void Soundboard::tidyLibrary()
{
    for (auto& p : pads)   // pictures still elsewhere: copied in
        if (p.image != juce::File() && ! inLibrary (p.image) && p.image.existsAsFile())
            p.image = copyInto (library.getChildFile ("Images"), p.image);
    for (int k = 0; k < kSbPads; ++k)
    {
        auto& p = pads[(size_t) k];
        if (p.isEmpty() || inLibrary (p.file) || ! p.file.existsAsFile()) continue;
        const auto trimIn = p.trimIn, trimOut = p.trimOut;
        setFile (k, p.file);   // copied in, the same sound: the trim stays
        p.trimIn = trimIn;
        p.trimOut = trimOut;
    }
    juce::Array<juce::File> files;
    library.findChildFiles (files, juce::File::findFiles, false);
    for (auto& f : files)
    {
        bool used = false;
        for (auto& p : pads) used |= p.file == f;
        if (! used && f.moveToTrash()) logLine ("soundboard: " + f.getFileName() + " is no longer used, moved to the recycle bin");
    }
    juce::Array<juce::File> images;
    library.getChildFile ("Images").findChildFiles (images, juce::File::findFiles, false);
    for (auto& f : images)
    {
        bool used = false;
        for (auto& p : pads) used |= p.image == f;
        if (! used && f.moveToTrash()) logLine ("soundboard: picture " + f.getFileName() + " is no longer used, moved to the recycle bin");
    }
}

bool Soundboard::exportSound (int pad, const juce::File& dest, bool trimmed, juce::String& error) const
{
    const auto& p = pads[(size_t) pad];
    if (! trimmed)
    {
        if (p.file.copyFileTo (dest)) return true;
        error = "cannot write " + dest.getFullPathName();
        return false;
    }
    const auto* s = owned[(size_t) pad].get();
    if (s == nullptr) { error = "the sound is not loaded"; return false; }
    const int a = juce::jlimit (0, s->length, (int) std::round (trimStart (pad) * s->rate));
    const int b = juce::jlimit (a, s->length, (int) std::round (trimEnd (pad) * s->rate));
    const int channels = p.info.channels == 1 ? 1 : 2;
    dest.deleteFile();
    std::unique_ptr<juce::OutputStream> os (dest.createOutputStream().release());
    if (os == nullptr) { error = "cannot write " + dest.getFullPathName(); return false; }
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (os.get(), s->rate, (unsigned int) channels, 24, {}, 0));
    if (w == nullptr) { error = "cannot write a WAV file"; return false; }
    os.release();
    const float* ch[2] = { s->l.data() + a, s->r.data() + a };
    if (! w->writeFromFloatArrays (ch, channels, b - a)) { error = "cannot write " + dest.getFullPathName(); return false; }
    return true;
}

void Soundboard::clearPad (int pad)
{
    ++loadSerial[(size_t) pad];
    pads[(size_t) pad] = {};
    padOut[(size_t) pad].store (0);
    padSample[(size_t) pad].store (nullptr, std::memory_order_release);
    retire (owned[(size_t) pad].release());
    gain[(size_t) pad]->reset();
    autoLevel[(size_t) pad]->reset();
    press[(size_t) pad]->reset();
    touched();
    if (onPadsChanged) onPadsChanged();
}

void Soundboard::swapPads (int a, int b)
{
    if (a == b) return;
    std::swap (pads[(size_t) a], pads[(size_t) b]);
    std::swap (owned[(size_t) a], owned[(size_t) b]);
    std::swap (loadSerial[(size_t) a], loadSerial[(size_t) b]);
    auto swapAtomic = [] (auto& x, auto& y) { auto t = x.load(); x.store (y.load()); y.store (t); };
    swapAtomic (padSample[(size_t) a], padSample[(size_t) b]);
    swapAtomic (padAuto[(size_t) a], padAuto[(size_t) b]);
    swapAtomic (padOut[(size_t) a], padOut[(size_t) b]);
    swapAtomic (padStart[(size_t) a], padStart[(size_t) b]);
    swapAtomic (padEnd[(size_t) a], padEnd[(size_t) b]);
    for (auto* arr : { &gain, &autoLevel, &press })
    {
        const float va = (*arr)[(size_t) a]->get(), vb = (*arr)[(size_t) b]->get();
        (*arr)[(size_t) a]->set (vb);
        (*arr)[(size_t) b]->set (va);
    }
    touched();
    if (onPadsChanged) onPadsChanged();
}

void Soundboard::copyPad (int from, int to)
{
    if (from == to) return;
    pads[(size_t) to] = pads[(size_t) from];
    padOut[(size_t) to].store (pads[(size_t) to].ownOut);
    for (auto* arr : { &gain, &autoLevel, &press }) (*arr)[(size_t) to]->set ((*arr)[(size_t) from]->get());
    if (pads[(size_t) to].isEmpty())
    {
        padSample[(size_t) to].store (nullptr, std::memory_order_release);
        retire (owned[(size_t) to].release());
    }
    else
        load (to);
    touched();
    if (onPadsChanged) onPadsChanged();
}

double Soundboard::trimStart (int pad) const
{
    const auto& p = pads[(size_t) pad];
    const double len = p.info.seconds;
    return juce::jlimit (0.0, len, p.trimIn >= 0.0 ? p.trimIn : p.info.soundStart);
}

double Soundboard::trimEnd (int pad) const
{
    const auto& p = pads[(size_t) pad];
    const double len = p.info.seconds;
    const double e = p.trimOut >= 0.0 ? p.trimOut : (p.info.soundEnd > 0.0 ? p.info.soundEnd : len);
    return juce::jlimit (trimStart (pad), len, e);
}

void Soundboard::setTrim (int pad, double in, double out)
{
    auto& p = pads[(size_t) pad];
    if (p.trimIn == in && p.trimOut == out) return;
    p.trimIn = in;
    p.trimOut = out;
    applyTrim (pad);
    touched();
}

void Soundboard::applyTrim (int pad)
{
    auto& p = pads[(size_t) pad];
    const auto* s = owned[(size_t) pad].get();
    if (s == nullptr || s->rate <= 0.0) return;
    const int a = juce::jlimit (0, s->length, (int) std::round (trimStart (pad) * s->rate));
    const int b = juce::jlimit (a, s->length, (int) std::round (trimEnd (pad) * s->rate));
    padStart[(size_t) pad].store (a);
    padEnd[(size_t) pad].store (b > a ? b : s->length);
    // AUTO levels what plays: loudness and peak of the trimmed part.
    float peak = 0.0f;
    for (int i = a; i < b; ++i) peak = juce::jmax (peak, std::abs (s->l[(size_t) i]), std::abs (s->r[(size_t) i]));
    p.info.peakDb = peak > 0.0f ? gainToDb (peak) : -100.0f;
    p.info.lufs = b > a ? sb::integratedLoudness (s->l.data() + a, s->r.data() + a, b - a, s->rate) : -100.0f;
    padAuto[(size_t) pad].store (sb::autoGainDb (p.info));
}

void Soundboard::movePad (int from, int to)
{
    if (from == to) return;
    const int step = to > from ? 1 : -1;
    for (int k = from; k != to; k += step) swapPads (k, k + step);
}

void Soundboard::setOwnOut (int pad, juce::uint32 mask)
{
    pads[(size_t) pad].ownOut = mask;
    padOut[(size_t) pad].store (mask);
    touched();
}

void Soundboard::load (int pad)
{
    auto& p = pads[(size_t) pad];
    const auto serial = ++loadSerial[(size_t) pad];
    if (p.isEmpty()) return;
    p.loading = true;
    p.error.clear();
    const auto file = p.file;
    const auto source = std::exchange (copyFrom[(size_t) pad], juce::File());
    const double r = rate.load();
    loadedRate = r;
    auto flag = alive;
    worker->pool.addJob ([this, flag, file, source, r, pad, serial]
    {
        auto* s = new sb::Sample();
        sb::Analysis info;
        juce::String err;
        bool ok = true;
        if (source != juce::File() && ! source.copyFileTo (file))
        {
            ok = false;
            err = "cannot copy it into " + file.getParentDirectory().getFullPathName();
        }
        if (ok) ok = sb::decode (file, r, *s, info, err);
        juce::MessageManager::callAsync ([this, flag, s, info, err, ok, pad, serial]
        {
            std::unique_ptr<sb::Sample> holder (s);
            if (! flag->load() || serial != loadSerial[(size_t) pad]) return;
            auto& p = pads[(size_t) pad];
            p.loading = false;
            p.info = info;
            p.error = ok ? juce::String() : err;
            if (ok)
            {
                padOut[(size_t) pad].store (p.ownOut);
                auto* old = owned[(size_t) pad].release();
                owned[(size_t) pad] = std::move (holder);
                applyTrim (pad);   // before the audio thread sees the sound
                padSample[(size_t) pad].store (owned[(size_t) pad].get(), std::memory_order_release);
                retire (old);
            }
            else
            {
                padSample[(size_t) pad].store (nullptr, std::memory_order_release);
                retire (owned[(size_t) pad].release());
                logLine ("soundboard: cannot load " + p.file.getFullPathName() + ": " + err);
            }
            if (onPadsChanged) onPadsChanged();
        });
    });
}

void Soundboard::retire (sb::Sample* s)
{
    if (s != nullptr) graveyard.emplace_back (s);
    collect();
}

void Soundboard::collect()
{
    graveyard.erase (std::remove_if (graveyard.begin(), graveyard.end(), [this] (const std::unique_ptr<sb::Sample>& s)
    {
        for (auto& u : inUse) if (u.load (std::memory_order_acquire) == s.get()) return false;
        return true;
    }), graveyard.end());
}

void Soundboard::tick()
{
    if (! graveyard.empty()) collect();
    const double r = rate.load();
    if (r != loadedRate && loadedRate != 0.0)
    {
        loadedRate = r;
        for (int p = 0; p < kSbPads; ++p)
            if (! pads[(size_t) p].isEmpty()) load (p);
    }
}

void Soundboard::setSampleRate (double r)
{
    if (r > 0.0) rate.store (r);
}

std::unique_ptr<juce::XmlElement> Soundboard::toXml (bool withView) const
{
    auto x = std::make_unique<juce::XmlElement> ("SOUNDBOARD");
    x->setAttribute ("cols", cols);
    x->setAttribute ("rows", rows);
    if (withView) x->setAttribute ("page", page);
    for (int k = 0; k < kSbPages; ++k)
        if (pageNames[(size_t) k] != "Page " + juce::String (k + 1))
        {
            auto* e = x->createNewChildElement ("PAGE");
            e->setAttribute ("index", k);
            e->setAttribute ("name", pageNames[(size_t) k]);
        }
    for (int p = 0; p < kSbPads; ++p)
    {
        const auto& pad = pads[(size_t) p];
        if (pad.isEmpty() && pad.name.isEmpty() && pad.icon.isEmpty() && pad.colour == 0 && pad.image == juce::File()) continue;
        auto* e = x->createNewChildElement ("PAD");
        e->setAttribute ("index", p);
        if (pad.name.isNotEmpty()) e->setAttribute ("name", pad.name);
        if (pad.icon.isNotEmpty()) e->setAttribute ("icon", pad.icon);
        if (pad.colour != 0) e->setAttribute ("colour", juce::String::toHexString ((int) pad.colour));
        if (! pad.isEmpty()) e->setAttribute ("file", pad.file.getFullPathName());
        if (pad.image != juce::File()) e->setAttribute ("image", pad.image.getFullPathName());
        if (pad.ownOut != 0) e->setAttribute ("out", (int) pad.ownOut);
        if (pad.trimIn >= 0.0) e->setAttribute ("in", pad.trimIn);
        if (pad.trimOut >= 0.0) e->setAttribute ("outAt", pad.trimOut);
    }
    return x;
}

void Soundboard::fromXml (const juce::XmlElement* x)
{
    cols = x != nullptr ? juce::jlimit (1, 16, x->getIntAttribute ("cols", 5)) : 5;
    rows = x != nullptr ? juce::jlimit (1, 16, x->getIntAttribute ("rows", 4)) : 4;
    while (cols * rows > kSbPagePads) rows = juce::jmax (1, rows - 1);
    if (x != nullptr && x->hasAttribute ("page")) page = juce::jlimit (0, kSbPages - 1, x->getIntAttribute ("page"));
    for (int k = 0; k < kSbPages; ++k) pageNames[(size_t) k] = "Page " + juce::String (k + 1);
    std::array<SbPad, kSbPads> next {};
    if (x != nullptr)
    {
        for (auto* e : x->getChildWithTagNameIterator ("PAGE"))
            if (const int k = e->getIntAttribute ("index", -1); k >= 0 && k < kSbPages)
                pageNames[(size_t) k] = e->getStringAttribute ("name", pageNames[(size_t) k]);
        for (auto* e : x->getChildWithTagNameIterator ("PAD"))
        {
            const int p = e->getIntAttribute ("index", -1);
            if (p < 0 || p >= kSbPads) continue;
            auto& pad = next[(size_t) p];
            pad.name = e->getStringAttribute ("name");
            pad.icon = e->getStringAttribute ("icon");
            pad.colour = (juce::uint32) e->getStringAttribute ("colour").getHexValue32();
            const auto file = e->getStringAttribute ("file"), image = e->getStringAttribute ("image");
            if (juce::File::isAbsolutePath (file)) pad.file = juce::File (file);
            if (juce::File::isAbsolutePath (image)) pad.image = juce::File (image);
            pad.ownOut = (juce::uint32) e->getIntAttribute ("out");
            pad.trimIn = e->getDoubleAttribute ("in", -1.0);
            pad.trimOut = e->getDoubleAttribute ("outAt", -1.0);
        }
    }
    // Only what changed: an undo of a rename does not decode every sound again.
    for (int p = 0; p < kSbPads; ++p)
    {
        auto& cur = pads[(size_t) p];
        auto& n = next[(size_t) p];
        const bool sameFile = cur.file == n.file;
        cur.name = n.name; cur.icon = n.icon; cur.colour = n.colour; cur.image = n.image; cur.ownOut = n.ownOut;
        const bool trimChanged = cur.trimIn != n.trimIn || cur.trimOut != n.trimOut;
        cur.trimIn = n.trimIn; cur.trimOut = n.trimOut;
        padOut[(size_t) p].store (n.ownOut);
        if (sameFile && (! cur.isEmpty() || owned[(size_t) p] == nullptr))
        {
            if (trimChanged) applyTrim (p);
            continue;
        }
        cur.file = n.file;
        cur.info = {};
        cur.error.clear();
        if (cur.isEmpty())
        {
            ++loadSerial[(size_t) p];
            cur.loading = false;
            padSample[(size_t) p].store (nullptr, std::memory_order_release);
            retire (owned[(size_t) p].release());
        }
        else
            load (p);
    }
    touched();
    if (onPadsChanged) onPadsChanged();
}

float Soundboard::progress (int pad) const noexcept
{
    float best = -1.0f;
    for (int v = 0; v < kSbVoices; ++v)
        if (shownPad[(size_t) v].load (std::memory_order_relaxed) == pad)
        {
            const int len = shownLen[(size_t) v].load (std::memory_order_relaxed);
            const float f = len > 0 ? (float) shownPos[(size_t) v].load (std::memory_order_relaxed) / (float) len : 0.0f;
            best = best < 0.0f ? f : juce::jmin (best, f);   // the newest voice is the one least far
        }
    return best;
}

int Soundboard::numPlaying() const noexcept
{
    int n = 0;
    for (auto& p : shownPad) n += p.load (std::memory_order_relaxed) >= 0 ? 1 : 0;
    return n;
}

//==============================================================================
// Audio thread
float Soundboard::padTargetGain (int pad) const noexcept
{
    const float g = autoLevel[(size_t) pad]->isOn() ? std::pow (10.0f, padAuto[(size_t) pad].load (std::memory_order_relaxed) * 0.05f)
                                                    : dbToGain (gain[(size_t) pad]->get());
    return g * dbToGain (level->get());
}

void Soundboard::scanTriggers() noexcept
{
    const uint32_t c = Param::changeCount();
    if (c == seenChange) return;
    seenChange = c;
    if (const auto v = stop->getVersion(); v != seenStop)
    {
        seenStop = v;
        if (stop->isOn())
        {
            stop->set (0.0f, true);
            for (int p = 0; p < kSbPads; ++p) stopPad (p);
        }
    }
    for (int p = 0; p < kSbPads; ++p)
    {
        auto* t = play[(size_t) p];
        const auto v = t->getVersion();
        if (v == seenPlay[(size_t) p]) continue;
        seenPlay[(size_t) p] = v;
        if (! t->isOn()) continue;
        t->set (0.0f, true);   // a trigger: back to off at once (the next press fires again)
        fire (p);
    }
}

void Soundboard::stopPad (int pad) noexcept
{
    const float fade = 1.0f / (float) juce::jmax (1.0, 0.012 * rate.load (std::memory_order_relaxed));   // 12 ms
    for (auto& v : voices)
        if (v.s != nullptr && v.pad == pad && ! v.stopping)
        {
            v.stopping = true;
            v.fadeStep = juce::jmax (1.0e-6f, v.gain * fade);
        }
}

void Soundboard::startVoice (int pad, const sb::Sample* s) noexcept
{
    int slot = -1;
    for (int v = 0; v < kSbVoices; ++v)
        if (voices[(size_t) v].s == nullptr) { slot = v; break; }
    if (slot < 0)   // all busy: the oldest makes room
    {
        uint32_t oldest = ~0u;
        for (int v = 0; v < kSbVoices; ++v)
            if (voices[(size_t) v].age < oldest) { oldest = voices[(size_t) v].age; slot = v; }
    }
    auto& v = voices[(size_t) slot];
    v = {};
    v.s = s;
    v.pad = pad;
    v.start = juce::jlimit (0, s->length, padStart[(size_t) pad].load (std::memory_order_relaxed));
    v.end = padEnd[(size_t) pad].load (std::memory_order_relaxed);
    if (v.end <= v.start || v.end > s->length) v.end = s->length;
    v.pos = v.start;
    v.gain = padTargetGain (pad);
    v.age = ++ageCounter;
    inUse[(size_t) slot].store (s, std::memory_order_release);
    shownLen[(size_t) slot].store (v.end - v.start, std::memory_order_relaxed);
    shownPos[(size_t) slot].store (0, std::memory_order_relaxed);
    shownPad[(size_t) slot].store (pad, std::memory_order_relaxed);
}

void Soundboard::fire (int pad) noexcept
{
    const auto* s = padSample[(size_t) pad].load (std::memory_order_acquire);
    if (s != nullptr && s->rate != rate.load (std::memory_order_relaxed)) s = nullptr;   // still decoding for a new rate
    const int own = juce::roundToInt (press[(size_t) pad]->get());
    const auto mode = (sb::Press) (own > 0 ? own - 1 : juce::roundToInt (pressMode->get()));
    bool playing = false;
    for (auto& v : voices) playing |= v.s != nullptr && v.pad == pad && ! v.stopping;
    switch (mode)
    {
        case sb::Press::playStop:
            if (playing) stopPad (pad);
            else if (s != nullptr) startVoice (pad, s);
            break;
        case sb::Press::restart:
            stopPad (pad);
            if (s != nullptr) startVoice (pad, s);
            break;
        case sb::Press::overlap:
            if (s != nullptr) startVoice (pad, s);
            break;
    }
}

bool Soundboard::render (int n, float* const* busL, float* const* busR) noexcept
{
    scanTriggers();
    if (stopRequest.load (std::memory_order_relaxed) >= 0)
        if (const int p = stopRequest.exchange (-1, std::memory_order_acquire); p >= 0 && p < kSbPads) stopPad (p);
    bool any = false;
    for (auto& v : voices) any |= v.s != nullptr;
    if (! any)
    {
        if (mixDirty)
        {
            std::memset (mixL.data(), 0, sizeof (float) * (size_t) kMaxBlock);
            std::memset (mixR.data(), 0, sizeof (float) * (size_t) kMaxBlock);
            mixDirty = false;
        }
        return false;
    }
    mixDirty = true;
    std::memset (mixL.data(), 0, sizeof (float) * (size_t) n);
    std::memset (mixR.data(), 0, sizeof (float) * (size_t) n);
    for (int vi = 0; vi < kSbVoices; ++vi)
    {
        auto& v = voices[(size_t) vi];
        if (v.s == nullptr) continue;
        const int cnt = juce::jmin (n, v.end - v.pos);
        const juce::uint32 own = padOut[(size_t) v.pad].load (std::memory_order_relaxed);
        float* dl = own != 0 ? tmpL.data() : mixL.data();
        float* dr = own != 0 ? tmpR.data() : mixR.data();
        if (own != 0)
        {
            std::memset (dl, 0, sizeof (float) * (size_t) n);
            std::memset (dr, 0, sizeof (float) * (size_t) n);
        }
        const float* sl = v.s->l.data() + v.pos;
        const float* sr = v.s->r.data() + v.pos;
        // A cut inside the sound (trim) gets a short fade, so it does not click.
        const int fadeIn = v.start > 0 ? (int) (0.003 * v.s->rate) : 0, fadeOut = v.end < v.s->length ? (int) (0.006 * v.s->rate) : 0;
        const bool edges = (fadeIn > 0 && v.pos < v.start + fadeIn) || (fadeOut > 0 && v.pos + cnt > v.end - fadeOut);
        auto edge = [&] (int i) -> float
        {
            if (! edges) return 1.0f;
            const int at = v.pos + i;
            float e = 1.0f;
            if (fadeIn > 0 && at < v.start + fadeIn) e = (float) (at - v.start) / (float) fadeIn;
            if (fadeOut > 0 && at > v.end - fadeOut) e = juce::jmin (e, (float) (v.end - at) / (float) fadeOut);
            return e;
        };
        float g = v.gain;
        int done = cnt;
        if (v.stopping)
        {
            for (int i = 0; i < cnt; ++i)
            {
                g -= v.fadeStep;
                if (g <= 0.0f) { g = 0.0f; done = i; break; }
                const float e = g * edge (i);
                dl[i] += sl[i] * e;
                dr[i] += sr[i] * e;
            }
        }
        else
        {
            const float target = padTargetGain (v.pad);
            const float step = cnt > 0 ? (target - g) / (float) cnt : 0.0f;
            for (int i = 0; i < cnt; ++i)
            {
                g += step;
                const float e = g * edge (i);
                dl[i] += sl[i] * e;
                dr[i] += sr[i] * e;
            }
            g = target;
        }
        v.gain = g;
        v.pos += done;
        if (own != 0)
            for (int b = 0; b < kMaxBuses; ++b)
                if ((own & (1u << b)) != 0 && busL[b] != nullptr)
                {
                    juce::FloatVectorOperations::add (busL[b], dl, n);
                    juce::FloatVectorOperations::add (busR[b], dr, n);
                }
        if (v.pos >= v.end || (v.stopping && g <= 0.0f))
        {
            v.s = nullptr;
            v.pad = -1;
            inUse[(size_t) vi].store (nullptr, std::memory_order_release);
            shownPad[(size_t) vi].store (-1, std::memory_order_relaxed);
        }
        else
            shownPos[(size_t) vi].store (v.pos - v.start, std::memory_order_relaxed);
    }
    return true;
}
} // namespace hydra
