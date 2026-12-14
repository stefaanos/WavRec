// WavRec - a "record the track to a WAV file" insert effect for the Akai MPC.
//
// Signal flow
//   input  ->  output            (audio passes through untouched, bit for bit)
//   input  ->  Rec Gain -> ring buffer -> writer thread -> WAV file on the drive
//
// Put it LAST in the track's insert chain (or on the master, if you want the whole mix):
// it records whatever reaches it, i.e. the sound of every effect above it.
//
// Threads (this is what keeps it light and glitch-free)
//   * process()  (audio thread): copies samples into a lock-free ring buffer. Nothing else.
//   * worker     (own thread, started in the constructor): watches the Record parameter, opens and
//                closes files, drains the ring buffer to disk, patches the WAV header, keeps the
//                on-screen texts up to date and asks the MPC to redraw them. ALL file I/O lives here,
//                so the audio thread never touches the disk (SDK rule).
//
// Format: stereo WAV, 44100 Hz (the MPC's fixed rate), 16-bit PCM (with TPDF dither) or 32-bit float.
// Files:  <drive>/Recordings/<prefix>/16bit/<prefix>_001.wav   (or .../32bit/ for 32-bit float takes),
//         _002, ... - it never overwrites an existing take. <drive> is the drive this plugin is installed on
//         (the folder that holds "VST2 Plugins"). When the plugin starts it creates the folders
//         Recordings/<every prefix>/16bit and /32bit once, so they are already there.
// Lock:   while a take is running, Format and Name are locked (greyed out on the screen, and any change
//         is put back by the worker), so a take can't be switched halfway.
// Names:  JAM / TRACK / BEAT / LIVE / TAKE / MIX / SONG / IDEA, or "Custom": prefix=... in Content/settings.txt
//
// Live screen: the MPC only re-reads a plugin's texts when the plugin asks for a display update
// (SDK: requestDisplayUpdate), so the worker asks whenever the timer / status / file name changes
// (at most about once a second). Set kLiveScreenRefresh to false to turn that off.
//
// Parameter indices are permanent once released (saved projects use the ids, the Knob FX mapping the indices).

#include "mpc_plugin.h"

#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
  #include <direct.h>
#else
  #include <dirent.h>
  #include <sys/stat.h>
  #include <sys/statvfs.h>
  #include <unistd.h>
#endif

namespace {

enum ParamIndex
{
    kRecGain = 0,   // dB, applied to the recording only (the monitored audio is never changed). Param 0 must be harmless.
    kRecord,        // STOP / REC
    kTime,          // read-only text: elapsed time / status
    kFormat,        // 16 bit / 32 float
    kName,          // file name prefix (choice)
    kPath,          // read-only text: folder the take goes to
    kNextFile,      // read-only text: file name of the take being / about to be recorded
    kSpace,         // read-only text: free space left on the drive that holds the plugin
    kCap0,          // kCap0..kCap0+7: fixed screen captions (the MPC draws these reliably as value texts)
    kNumParams = kCap0 + 8
};

enum Format   { kFmt16 = 0, kFmt32f = 1 };
enum Status   { kReady = 0, kRecording = 1, kSaved = 2, kError = 3 };

constexpr bool     kLiveScreenRefresh = true;         // ask the MPC to redraw when texts change
constexpr uint32_t kRingSamples  = 1u << 19;          // floats (L,R interleaved): ~5.9 s of stereo, 2 MB
constexpr uint32_t kRingMask     = kRingSamples - 1u;
constexpr int      kPollMs       = 10;                // worker tick
constexpr int      kSpaceTicks   = 1000;              // free space is re-read every 10 s (1000 ticks)
constexpr int      kStartTicks   = 5;                 // Record must stay ON this many ticks before a take starts
                                                      // (swallows the transient when a project/state load sets it)
constexpr int      kHeaderTicks  = 200;               // refresh the WAV header every ~2 s (crash/power-loss safety)
constexpr int      kSavedShowMs  = 1000;              // "Saved" stays this long, then "Ready"
constexpr int      kErrorShowMs  = 3000;
constexpr int      kRefreshMinMs = 250;               // never ask for a redraw more often than this
constexpr uint32_t kMaxDataBytes = 0xF0000000u;       // stop before the 4 GB WAV limit

// Screen captions, max. 31 characters (SDK display limit). Indexed by (parameter - kCap0).
const char* const kCaptions[8] = {
    "RECORDER", "REC GAIN (dB)", "TIMER", "BITRATE", "FILE NAME  (turn the knob)", "RECORDING TO",
    "BITRATE (locked: recording)", "FILE NAME  (locked: recording)"
};

const char* const kPrefixNames[] = { "JAM", "TRACK", "BEAT", "LIVE", "TAKE", "MIX", "SONG", "IDEA" };
constexpr int kNumPrefixNames = (int)(sizeof(kPrefixNames) / sizeof(kPrefixNames[0]));   // "Custom" = this index

// ---- small file helpers (worker thread only) ------------------------------------------------
bool isDirectory(const std::string& p)
{
#if defined(_WIN32)
    return !p.empty();   // native Windows build is only for the host simulator
#else
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

#if defined(_WIN32)
bool pathExists(const std::string& p)
{
    std::FILE* f = std::fopen(p.c_str(), "rb");
    if (f == nullptr) return false;
    std::fclose(f);
    return true;
}
#endif

// mkdir -p
bool makeDirs(const std::string& path)
{
    if (path.empty()) return false;
    size_t i = 0;
    while (i <= path.size())
    {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        const std::string cur = path.substr(0, j);
        if (!cur.empty() && !isDirectory(cur))
        {
#if defined(_WIN32)
            if (_mkdir(cur.c_str()) != 0 && errno != EEXIST) return false;
#else
            if (::mkdir(cur.c_str(), 0777) != 0 && errno != EEXIST) return false;
#endif
        }
        i = j + 1;
    }
    return isDirectory(path);
}

std::string parentOf(const std::string& p)
{
    const size_t i = p.find_last_of('/');
    return i == std::string::npos ? std::string() : (i == 0 ? std::string("/") : p.substr(0, i));
}
std::string baseOf(const std::string& p)
{
    const size_t i = p.find_last_of('/');
    return i == std::string::npos ? p : p.substr(i + 1);
}

// "/media/very/long/path" -> ".../long/path" (keeps the END of the path, which is what matters)
std::string shortenLeft(const std::string& s, size_t maxChars)
{
    if (s.size() <= maxChars) return s;
    size_t pos = s.size() - (maxChars - 3);
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) ++pos;   // don't cut a UTF-8 character
    return "..." + s.substr(pos);
}

// Keep file names safe on FAT/exFAT SD cards and USB drives.
std::string sanitizePrefix(const std::string& in)
{
    std::string out;
    for (char c : in)
    {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_';
        if (ok) out.push_back(c);
        else if (c == ' ') out.push_back('_');
        if (out.size() >= 20) break;                 // keeps "<prefix>_001.wav" inside the 31-character display limit
    }
    return out.empty() ? std::string("REC") : out;
}

// Content/settings.txt: a line  prefix=MyBand  (used when Name = Custom). '#' starts a comment.
std::string readCustomPrefix()
{
    std::string text;
    if (!mpc::readTextFile(mpc::contentPath("settings.txt"), text)) return std::string();
    size_t pos = 0;
    while (pos < text.size())
    {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t s = 0; while (s < line.size() && (line[s] == ' ' || line[s] == '\t')) ++s;
        line = line.substr(s);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq), val = line.substr(eq + 1);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        size_t v = 0; while (v < val.size() && (val[v] == ' ' || val[v] == '\t')) ++v;
        val = val.substr(v);
        for (char& c : key) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (key == "prefix") return val;
    }
    return std::string();
}

// Next free take number for "<prefix>_NNN.wav" in a folder: highest existing number + 1.
int nextTakeNumber(const std::string& folder, const std::string& prefix)
{
    int highest = 0;
#if !defined(_WIN32)
    if (DIR* d = ::opendir(folder.c_str()))
    {
        const std::string head = prefix + "_";
        while (const dirent* e = ::readdir(d))
        {
            const std::string name = e->d_name;
            if (name.size() <= head.size() + 4 || name.compare(0, head.size(), head) != 0) continue;
            if (name.compare(name.size() - 4, 4, ".wav") != 0 && name.compare(name.size() - 4, 4, ".WAV") != 0) continue;
            const std::string digits = name.substr(head.size(), name.size() - head.size() - 4);
            bool allDigits = !digits.empty() && digits.size() <= 6;
            for (char c : digits) if (c < '0' || c > '9') { allDigits = false; break; }
            if (allDigits) { const int n = std::atoi(digits.c_str()); if (n > highest) highest = n; }
        }
        ::closedir(d);
    }
#else
    for (int i = 1; i < 10000; ++i)
    {
        char num[16]; std::snprintf(num, sizeof(num), "_%03d.wav", i);
        if (pathExists(folder + "/" + prefix + num)) highest = i;
    }
#endif
    return highest + 1;
}

// Free space (bytes available to a normal user) of the drive that holds `path`, as short text: "12.4 GB".
// Binary units (1 GB = 1024 x 1024 x 1024 bytes) because that is what the MPC itself shows in its Free Space dialog.
std::string freeSpaceText(const std::string& path)
{
#if !defined(_WIN32)
    struct statvfs v;
    if (::statvfs(path.c_str(), &v) != 0) return "unknown";
    const double bytes = (double)v.f_bavail * (double)v.f_frsize;
    char buf[32];
    const double KB = 1024.0, MB = KB * 1024.0, GB = MB * 1024.0, TB = GB * 1024.0;
    if (bytes >= TB)       std::snprintf(buf, sizeof(buf), "%.2f TB", bytes / TB);
    else if (bytes >= GB)  std::snprintf(buf, sizeof(buf), "%.1f GB", bytes / GB);
    else if (bytes >= MB)  std::snprintf(buf, sizeof(buf), "%.0f MB", bytes / MB);
    else                   std::snprintf(buf, sizeof(buf), "%.0f KB", bytes / KB);
    return buf;
#else
    (void)path;
    return "n/a";
#endif
}

using Clock = std::chrono::steady_clock;
inline long msSince(Clock::time_point t) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); }

} // namespace

class WavRec : public mpc::Plugin
{
public:
    WavRec() : mpc::Plugin(makeInfo()), ring_(kRingSamples, 0.0f)
    {
        // Parameter order = ParamIndex. "id" strings are saved in projects: never rename.
        addParam(mpc::floatParam("recgain", "Rec Gain", -12.0f, 12.0f, 0.0f, "dB", 1));

        mpc::Param rec = mpc::choiceParam("record", "Record", { "STOP", "REC" }, 0);
        rec.automatable = false;                     // never start a take from automation
        addParam(rec);

        mpc::Param time = mpc::floatParam("time", "Time", 0.0f, 1.0f, 0.0f, "", 0);
        time.automatable = false;                    // display only: text comes from formatValue()
        addParam(time);

        addParam(mpc::choiceParam("format", "Format", { "16 bit", "32 float" }, kFmt16));
        addParam(mpc::choiceParam("name",   "Name",   { "JAM", "TRACK", "BEAT", "LIVE", "TAKE", "MIX", "SONG", "IDEA", "Custom" }, 0));

        mpc::Param path = mpc::floatParam("path", "Path", 0.0f, 1.0f, 0.0f, "", 0);
        path.automatable = false;                    // display only
        addParam(path);
        mpc::Param nextFile = mpc::floatParam("nextfile", "Next File", 0.0f, 1.0f, 0.0f, "", 0);
        nextFile.automatable = false;                // display only
        addParam(nextFile);
        mpc::Param space = mpc::floatParam("space", "Space", 0.0f, 1.0f, 0.0f, "", 0);
        space.automatable = false;                   // display only
        addParam(space);

        static const char* const capIds[8]   = { "cap1", "cap2", "cap3", "cap4", "cap5", "cap6", "cap7", "cap8" };
        static const char* const capNames[8] = { "Caption 1", "Caption 2", "Caption 3", "Caption 4", "Caption 5", "Caption 6", "Caption 7", "Caption 8" };
        for (int i = 0; i < 8; ++i)
        {
            mpc::Param cap = mpc::floatParam(capIds[i], capNames[i], 0.0f, 1.0f, 0.0f, "", 0);
            cap.automatable = false;                 // display only: the text is fixed
            addParam(cap);
        }

        // Selecting the program (the host does it after load) leaves everything stopped.
        addProgram("Default", { 0.0f, 0.0f, 0.0f, (float)kFmt16, 0.0f, 0.0f, 0.0f, 0.0f,
                                0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f });

        worker_ = std::thread([this] { workerLoop(); });   // last thing: every member is ready
    }

    ~WavRec() override
    {
        quit_.store(true);
        if (worker_.joinable()) worker_.join();      // the worker finishes and closes any open take
    }

    void prepare(double sampleRate, int maxBlockSize) override
    {
        (void)maxBlockSize;
        sampleRate_.store((int)std::lround(sampleRate));   // 44100 on the MPC
    }

    // Nothing to clear: a take in progress must survive a resume.
    void reset() override {}

    // ------------------------------------------------------------------------------------------
    // Audio thread. In place on the MPC (inputs == outputs); handles separate buffers too.
    // ------------------------------------------------------------------------------------------
    void process(mpc::ProcessContext& ctx) override
    {
        const int n = ctx.numFrames;

        const float* inL = (ctx.inputs != nullptr && ctx.numInputs > 0) ? ctx.inputs[0] : nullptr;
        const float* inR = (ctx.inputs != nullptr && ctx.numInputs > 1) ? ctx.inputs[1] : inL;

        // Pass-through (only copies when the host hands us separate buffers).
        for (int ch = 0; ch < ctx.numOutputs && ch < 2; ++ch)
        {
            const float* src = (ch == 0) ? inL : inR;
            if (ctx.outputs[ch] == nullptr) continue;
            if (src == nullptr)            std::memset(ctx.outputs[ch], 0, sizeof(float) * (size_t)n);
            else if (src != ctx.outputs[ch]) std::memcpy(ctx.outputs[ch], src, sizeof(float) * (size_t)n);
        }

        if (inL == nullptr) return;

        // Rec Gain (dB -> linear), once per block.
        const float target = std::pow(10.0f, get(kRecGain) * 0.05f);

        if (!pushing_.load(std::memory_order_acquire)) { lastGain_ = target; return; }

        // Room check: if the writer thread ever falls behind (slow SD card), drop this block
        // rather than block the audio thread, and remember that it happened.
        uint32_t w = writePos_.load(std::memory_order_relaxed);
        const uint32_t r = readPosShared_.load(std::memory_order_acquire);
        if ((uint32_t)(w - r) + (uint32_t)n * 2u > kRingSamples)
        {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            lastGain_ = target;
            return;
        }

        // Rec Gain: ramped across the block to avoid zipper noise.
        float g = lastGain_;
        const float step = (target - g) / (float)n;
        for (int i = 0; i < n; ++i)
        {
            g += step;
            ring_[(w++) & kRingMask] = inL[i] * g;
            ring_[(w++) & kRingMask] = inR[i] * g;
        }
        lastGain_ = target;
        writePos_.store(w, std::memory_order_release);
        framesRecorded_.fetch_add((uint32_t)n, std::memory_order_relaxed);
    }

    // Texts for the screen. Re-read by the MPC when the worker asks for a display update.
    bool formatValue(int index, float plainValue, std::string& out) override
    {
        (void)plainValue;
        if (index >= kCap0 && index < kCap0 + 8) { out = kCaptions[index - kCap0]; return true; }
        if (index == kPath || index == kNextFile || index == kSpace)
        {
            std::lock_guard<std::mutex> g(textMutex_);
            out = texts_[textSlot(index)];
            return true;
        }
        if (index != kTime) return false;
        char buf[24];
        switch (status_.load())
        {
            case kRecording:
            {
                const int s = (int)(framesRecorded_.load() / (uint32_t)rate());
                std::snprintf(buf, sizeof(buf), "%d:%02d%s", s / 60, s % 60, dropped_.load() ? "!" : "");
                out = buf; break;
            }
            case kSaved: out = "Saved"; break;
            case kError: out = "ERROR"; break;
            default:     out = "Ready"; break;
        }
        return true;
    }

    // A project load must never start a take by itself, even if the project was saved while recording.
    // loadExtraState only raises a flag; the worker thread then puts Record back to STOP (see workerLoop).
    void saveExtraState(std::vector<uint8_t>& out) override { out.push_back(1); }   // non-empty so loadExtraState runs
    void loadExtraState(const uint8_t* data, size_t size) override
    {
        (void)data; (void)size;
        clearRecord_.store(true);
    }

private:
    static mpc::PluginInfo makeInfo()
    {
        mpc::PluginInfo info;
        info.name         = "WavRec";
        info.vendor       = "Stefaan Adriansens";   // must match plugin.json "manufacturer"
        info.uniqueId     = MPC_FOURCC(kUid[0], kUid[1], kUid[2], kUid[3]);   // must match plugin.json "uid"
        info.version      = 1000;
        info.isInstrument = false;
        info.numInputs    = 2;
        info.numOutputs   = 2;
        info.tailSamples  = 1;                       // no tail
        return info;
    }

    static constexpr char kUid[5] = "SkQT";

    int rate() const { const int r = sampleRate_.load(); return r > 0 ? r : 44100; }

    // ------------------------------------------------------------------------------------------
    // Screen texts (worker thread writes, the host reads them through formatValue)
    // ------------------------------------------------------------------------------------------
    // The Time parameter's VALUE changes once a second and on every status change.
    void publishTime()
    {
        // The value must change EVERY second, however long the take is: the MPC only redraws the timer when it
        // does. (An earlier version stopped at 59:59 and the clock froze on screen after one hour.)
        const int secs = (int)(framesRecorded_.load() / (uint32_t)rate());
        const float norm = ((float)status_.load() + (float)(secs % 3600) / 3600.0f) / 4.0f;
        if (norm != lastTimeNorm_) { lastTimeNorm_ = norm; setNormalised(kTime, norm); dirty_ = true; }
    }

    static int textSlot(int param) { return param == kPath ? 0 : (param == kNextFile ? 1 : 2); }

    void setText(int param, const std::string& s)
    {
        const int slot = textSlot(param);
        bool changed = false;
        {
            std::lock_guard<std::mutex> g(textMutex_);
            if (texts_[slot] != s) { texts_[slot] = s; changed = true; }
        }
        if (changed)
        {
            textRev_[slot] = (textRev_[slot] + 1) % 997;
            setNormalised(param, (float)textRev_[slot] / 997.0f);
            dirty_ = true;
        }
    }

    // Ask the MPC to redraw (at most every kRefreshMinMs, and only when something changed).
    void refreshScreenIfNeeded()
    {
        if (!kLiveScreenRefresh || !dirty_) return;
        if (msSince(lastRefresh_) < kRefreshMinMs) return;
        dirty_ = false;
        lastRefresh_ = Clock::now();
        requestDisplayUpdate();
    }

    // ---- where and what ----------------------------------------------------------------------
    // Root of the drive this plugin is installed on:  <root>/VST2 Plugins/<Mfg> - VST - <Name>
    static std::string driveRoot()
    {
        const std::string& pf = mpc::pluginFolder();
        const std::string vst2 = parentOf(pf);
        if (!pf.empty() && baseOf(vst2) == "VST2 Plugins") return parentOf(vst2);
        return pf.empty() ? std::string(".") : pf;                 // e.g. under the host simulator
    }

    static std::string recordingsFolder() { return driveRoot() + "/Recordings"; }

    // <drive>/Recordings/<prefix>/16bit  or  /32bit
    static std::string takeFolder(const std::string& prefix, int formatIdx)
    {
        return recordingsFolder() + "/" + prefix + (formatIdx == 1 ? "/32bit" : "/16bit");
    }

    // Once, when the plugin starts: Recordings/<prefix>/16bit and /32bit for every prefix name.
    void createPrefixFolders()
    {
        std::vector<std::string> names;
        for (int i = 0; i < kNumPrefixNames; ++i) names.push_back(sanitizePrefix(kPrefixNames[i]));
        const std::string custom = readCustomPrefix();
        if (!custom.empty()) names.push_back(sanitizePrefix(custom));
        for (const std::string& n : names)
            for (int f = 0; f < 2; ++f)
                if (!makeDirs(takeFolder(n, f))) { mpc::log("WavRec: cannot create folder %s", takeFolder(n, f).c_str()); return; }
    }

    std::string choosePrefix() const
    {
        const int nameIdx = getInt(kName);
        if (nameIdx >= 0 && nameIdx < kNumPrefixNames) return sanitizePrefix(kPrefixNames[nameIdx]);
        return sanitizePrefix(readCustomPrefix());
    }

    // Folder and file name of the take being recorded / the next take.
    void refreshPathTexts()
    {
        std::string folder, file;
        if (active_) { folder = parentOf(currentPath_); file = baseOf(currentPath_); }
        else
        {
            const std::string prefix = choosePrefix();
            folder = takeFolder(prefix, getInt(kFormat));
            char num[16]; std::snprintf(num, sizeof(num), "_%03d.wav", nextTakeNumber(folder, prefix));
            file = prefix + num;
        }
        // The SDK cuts display texts at 31 characters, so show "<drive name>/Recordings/JAM/16bit/".
        const std::string root = driveRoot();
        std::string shown = folder + "/";
        if (!root.empty() && root != "/" && folder.compare(0, root.size(), root) == 0)
            shown = baseOf(root) + folder.substr(root.size()) + "/";
        setText(kPath, shortenLeft(shown, 31));
        setText(kNextFile, file);
        lastSig_ = signature();
    }

    // Free space of the drive that holds the plugin. A single cheap system call, on the worker thread only.
    // The title is part of the text ("Remaining Space: 181.6 GB"), so it is always shown together with the number.
    void refreshSpace() { setText(kSpace, "Remaining Space: " + freeSpaceText(driveRoot())); }

    std::string signature() const { return std::to_string(getInt(kName)) + "/" + std::to_string(getInt(kFormat)) + (active_ ? "/rec" : "/idle"); }

    // ------------------------------------------------------------------------------------------
    // Worker thread: the only place that touches the disk.
    // ------------------------------------------------------------------------------------------
    void workerLoop()
    {
        int wantTicks = 0, headerTicks = 0, pathTicks = 0, spaceTicks = 0;
        createPrefixFolders();                       // once, at start
        refreshPathTexts();
        refreshSpace();
        while (!quit_.load())
        {
            if (clearRecord_.exchange(false) && !active_ && getInt(kRecord) == 1)
            {
                set(kRecord, 0.0f);                  // state load asked for REC: stay stopped
                wantTicks = 0;
            }
            const bool want = getInt(kRecord) == 1;
            if (!active_)
            {
                wantTicks = want ? wantTicks + 1 : 0;
                if (wantTicks >= kStartTicks)
                {
                    wantTicks = 0; headerTicks = 0;
                    if (!beginTake()) { statusChanged(kError); set(kRecord, 0.0f); }
                }
            }
            else
            {
                drain();
                if (getInt(kFormat) != lockedFormat_) set(kFormat, (float)lockedFormat_);   // locked while recording
                if (getInt(kName)   != lockedName_)   set(kName,   (float)lockedName_);
                if (++headerTicks >= kHeaderTicks) { headerTicks = 0; refreshHeader(); }
                if (!want || failed_ || dataBytes_ >= kMaxDataBytes)
                {
                    endTake();
                    if (failed_ || want) set(kRecord, 0.0f);   // disk full / size limit: flip the switch back
                }
            }

            // "Saved" shows for one second, then "Ready" (and ERROR for a few seconds).
            if (!active_ && status_.load() == kSaved && msSince(statusSince_) >= kSavedShowMs) statusChanged(kReady);
            if (!active_ && status_.load() == kError && msSince(statusSince_) >= kErrorShowMs) statusChanged(kReady);

            publishTime();
            if (++spaceTicks >= kSpaceTicks) { spaceTicks = 0; refreshSpace(); }   // every 10 seconds
            if (++pathTicks >= 100 || signature() != lastSig_)   // every second, or at once when the name changed
            {
                pathTicks = 0;
                if (!active_ || signature() != lastSig_) refreshPathTexts();
            }
            refreshScreenIfNeeded();
            std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
        }
        if (active_) endTake();
    }

    void statusChanged(int s)
    {
        status_.store(s);
        statusSince_ = Clock::now();
        dirty_ = true;
        lastRefresh_ = Clock::now() - std::chrono::milliseconds(kRefreshMinMs);   // show status changes at once
    }

    bool beginTake()
    {
        const std::string prefix = choosePrefix();
        const int formatIdx = getInt(kFormat) == 1 ? 1 : 0;
        const std::string folder = takeFolder(prefix, formatIdx);
        if (!makeDirs(folder)) { mpc::log("WavRec: cannot create folder %s", folder.c_str()); return false; }

        char num[16];
        std::snprintf(num, sizeof(num), "_%03d.wav", nextTakeNumber(folder, prefix));
        const std::string path = folder + "/" + prefix + num;

        file_ = std::fopen(path.c_str(), "wb");
        if (file_ == nullptr) { mpc::log("WavRec: cannot create %s", path.c_str()); return false; }

        format_  = formatIdx == 1 ? kFmt32f : kFmt16;
        lockedFormat_ = formatIdx;
        lockedName_   = getInt(kName);
        takeRate_ = rate();
        dataBytes_ = 0;
        failed_ = false;
        if (!writeHeader(0)) { std::fclose(file_); file_ = nullptr; return false; }

        // Start with an empty ring: the audio thread only pushes after pushing_ goes true.
        readPos_ = writePos_.load(std::memory_order_acquire);
        readPosShared_.store(readPos_, std::memory_order_release);
        framesRecorded_.store(0);
        dropped_.store(0);
        lastGain_ = std::pow(10.0f, get(kRecGain) * 0.05f);
        active_ = true;
        currentPath_ = path;
        statusChanged(kRecording);
        refreshPathTexts();                           // the screen now shows the file being recorded
        pushing_.store(true, std::memory_order_release);
        mpc::log("WavRec: recording to %s", path.c_str());
        return true;
    }

    void endTake()
    {
        pushing_.store(false, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(25));   // let an in-flight block finish
        drain();
        if (file_ != nullptr)
        {
            writeHeader(dataBytes_);                  // final, correct sizes
            std::fflush(file_);
#if !defined(_WIN32)
            if (failed_)                              // e.g. drive full: cut off any half-written block at the end
                (void)::ftruncate(::fileno(file_), (off_t)((format_ == kFmt32f ? 58u : 44u) + dataBytes_));
            ::fsync(::fileno(file_));
#endif
            std::fclose(file_);
            file_ = nullptr;
        }
        active_ = false;
        statusChanged(failed_ ? kError : kSaved);
        refreshPathTexts();                           // now shows the NEXT file name
        refreshSpace();
    }

    // Move everything the audio thread has queued into the file.
    void drain()
    {
        if (file_ == nullptr) return;
        const uint32_t w = writePos_.load(std::memory_order_acquire);
        while ((uint32_t)(w - readPos_) > 0 && !failed_)
        {
            uint32_t count = w - readPos_;
            if (count > 4096u) count = 4096u;
            count &= ~1u;                              // whole stereo frames
            if (count == 0) break;
            chunk_.clear();
            if (format_ == kFmt16)
            {
                for (uint32_t i = 0; i < count; ++i)
                {
                    const int16_t s = toPcm16(ring_[(readPos_ + i) & kRingMask]);
                    chunk_.push_back((uint8_t)(s & 0xFF));
                    chunk_.push_back((uint8_t)((s >> 8) & 0xFF));
                }
            }
            else
            {
                for (uint32_t i = 0; i < count; ++i)
                {
                    const float x = ring_[(readPos_ + i) & kRingMask];
                    uint8_t b[4]; std::memcpy(b, &x, 4);   // MPC CPUs are little-endian
                    chunk_.insert(chunk_.end(), b, b + 4);
                }
            }
            if (std::fwrite(chunk_.data(), 1, chunk_.size(), file_) != chunk_.size()) { failed_ = true; break; }
            dataBytes_ += (uint32_t)chunk_.size();
            readPos_ += count;
            readPosShared_.store(readPos_, std::memory_order_release);
        }
    }

    // TPDF dither (+-1 LSB) and clip to 16 bit.
    int16_t toPcm16(float x)
    {
        rng_ = rng_ * 1664525u + 1013904223u; const float r1 = (float)(rng_ >> 8) * (1.0f / 16777216.0f);
        rng_ = rng_ * 1664525u + 1013904223u; const float r2 = (float)(rng_ >> 8) * (1.0f / 16777216.0f);
        float v = x * 32767.0f + (r1 - r2);
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        return (int16_t)std::lround(v);
    }

    // ---- WAV header (little-endian, written explicitly) -------------------------------------
    void put32(uint8_t*& p, uint32_t v) { for (int i = 0; i < 4; ++i) *p++ = (uint8_t)(v >> (8 * i)); }
    void put16(uint8_t*& p, uint16_t v) { *p++ = (uint8_t)v; *p++ = (uint8_t)(v >> 8); }
    void putTag(uint8_t*& p, const char* t) { std::memcpy(p, t, 4); p += 4; }

    bool writeHeader(uint32_t dataBytes)
    {
        const bool f32 = (format_ == kFmt32f);
        const uint16_t bits = f32 ? 32 : 16, channels = 2;
        uint8_t h[64]; uint8_t* p = h;
        const uint32_t fmtSize  = f32 ? 18u : 16u;
        const uint32_t headSize = 12u + 8u + fmtSize + (f32 ? 12u : 0u) + 8u;   // up to and including "data" + size
        putTag(p, "RIFF"); put32(p, headSize - 8u + dataBytes);
        putTag(p, "WAVE");
        putTag(p, "fmt "); put32(p, fmtSize);
        put16(p, f32 ? 3 : 1);                          // 1 = PCM, 3 = IEEE float
        put16(p, channels); put32(p, (uint32_t)takeRate_);
        put32(p, (uint32_t)takeRate_ * channels * bits / 8);
        put16(p, (uint16_t)(channels * bits / 8)); put16(p, bits);
        if (f32)
        {
            put16(p, 0);                                // cbSize
            putTag(p, "fact"); put32(p, 4); put32(p, dataBytes / (channels * 4u));
        }
        putTag(p, "data"); put32(p, dataBytes);
        if (std::fseek(file_, 0, SEEK_SET) != 0) return false;
        if (std::fwrite(h, 1, (size_t)(p - h), file_) != (size_t)(p - h)) return false;
        return std::fseek(file_, 0, SEEK_END) == 0;
    }

    void refreshHeader()
    {
        if (file_ == nullptr) return;
        if (!writeHeader(dataBytes_)) failed_ = true;
        std::fflush(file_);
    }

    // ---- state ---------------------------------------------------------------------------------
    // shared between audio thread and worker (32-bit counters wrap safely; the ring size is a power of two)
    std::vector<float>     ring_;
    std::atomic<uint32_t>  writePos_{0};
    std::atomic<uint32_t>  readPosShared_{0};
    std::atomic<uint32_t>  framesRecorded_{0};
    std::atomic<uint32_t>  dropped_{0};
    std::atomic<bool>      pushing_{false};
    std::atomic<int>       status_{kReady};
    std::atomic<int>       sampleRate_{44100};
    std::atomic<bool>      quit_{false};
    std::atomic<bool>      clearRecord_{false};
    float                  lastGain_ = 1.0f;            // audio thread only

    // screen texts (written by the worker, read by formatValue on the host's thread)
    std::mutex             textMutex_;
    std::string            texts_[3];

    // worker thread only
    int                    textRev_[3] = {};
    bool                   dirty_ = false;
    Clock::time_point      lastRefresh_ = Clock::now();
    Clock::time_point      statusSince_ = Clock::now();
    std::string            currentPath_, lastSig_;
    float                  lastTimeNorm_ = -1.0f;
    std::thread            worker_;
    std::FILE*             file_ = nullptr;
    bool                   active_ = false;
    bool                   failed_ = false;
    int                    format_ = kFmt16;
    int                    lockedFormat_ = 0, lockedName_ = 0;
    int                    takeRate_ = 44100;
    uint32_t               readPos_ = 0;
    uint32_t               dataBytes_ = 0;
    uint32_t               rng_ = 12345u;
    std::vector<uint8_t>   chunk_;
};

// Creates the exported VSTPluginMain entry point. Keep it last.
MPC_PLUGIN_ENTRY(WavRec)
