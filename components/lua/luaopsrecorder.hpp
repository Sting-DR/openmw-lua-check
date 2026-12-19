// OpenMW Lua profiler v3. The Lua state is serialized by OpenMW.
// Only the writer thread touches the files. It sees immutable names and copied counters.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <locale>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace LuaUtil
{
    class LuaOpsRecorder
    {
        using U = std::uint64_t;
        using Clock = std::chrono::steady_clock;
        using Point = Clock::time_point;
        static U ns(Clock::duration d) noexcept
        {
            return static_cast<U>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
        }
        static double ms(U n) noexcept { return static_cast<double>(n) / 1000000.; }
        struct Cpu
        {
            U time = 0, cycles = 0;
            bool valid = false;
        };
        static Cpu threadCpu() noexcept;
        static U delta(U newer, U older) noexcept { return newer >= older ? newer - older : 0; }

        struct Data
        {
            U ops = 0, wall = 0, cpu = 0, cycles = 0, calls = 0, longest = 0, bytes = 0, growths = 0, failed = 0;
            void add(const Data& d) noexcept
            {
                ops += d.ops;
                wall += d.wall;
                cpu += d.cpu;
                cycles += d.cycles;
                calls += d.calls;
                longest = std::max(longest, d.longest);
                bytes += d.bytes;
                growths += d.growths;
                failed += d.failed;
            }
        };
        struct Script;
        struct Slot
        {
            const Script* owner;
            const std::string label;
            Data data{};
            bool touched = false;
        };
        struct Script
        {
            const std::string name;
            std::map<std::string, Slot, std::less<>> slots;
            Slot* last = nullptr;
            explicit Script(std::string_view n)
                : name(n)
            {
            }
        };
        struct Context
        {
            Slot* slot = nullptr;
            Context* parent = nullptr;
            Point start{};
            Cpu before{};
            U nestedNs = 0, nestedCpu = 0, nestedCycles = 0;
            bool cpuError = false;
        };
        struct Sample
        {
            const Slot* slot;
            Data data;
        };
        struct Frame
        {
            U number = 0, elapsed = 0, duration = 0, gc = 0, steps = 0, full = 0, heap = 0, otherBytes = 0;
            std::size_t end = 0;
            std::string mark;
        };
        struct Batch
        {
            std::vector<Frame> frames;
            std::vector<Sample> samples;
            U dropped = 0, lostFrames = 0, segment = 0;
        };
        struct Stats
        {
            Data sum{};
            U peakOps = 0, opsFrame = 0, peakWall = 0, wallFrame = 0, callFrame = 0;
            std::vector<U> series;
            void merge(const Data& d, U number, std::size_t offset, bool samples)
            {
                if (d.ops > peakOps)
                {
                    peakOps = d.ops;
                    opsFrame = number;
                }
                if (d.wall > peakWall)
                {
                    peakWall = d.wall;
                    wallFrame = number;
                }
                if (d.longest > sum.longest)
                    callFrame = number;
                sum.add(d);
                if (samples)
                {
                    series.resize(offset + 1);
                    series[offset] = d.wall;
                }
            }
        };

        bool mStarted = false, mArmed = false, mActive = false, mTiming = false, mCpu = false;
        bool mAlloc = false, mHandlers = false, mSeries = false, mDetailed = false;
        U mInterval = 1000, mSpikeOps = 10000, mSpikeMs = 30, mSpikeLuaMs = 5, mSpikeGcMs = 2, mSpikeKB = 0;
        U mSession = 0, mFrame = 0, mSegment = 0, mDropped = 0, mLostFrames = 0;
        Point mStart{}, mLast{}, mWindow{};
        Frame mPending{};
        Context* mCurrent = nullptr;
        std::map<std::string, Script, std::less<>> mScripts;
        std::vector<Script*> mCache;
        std::vector<Slot*> mTouched;
        Batch mBatch;
        std::filesystem::path mPath;
        std::mutex mMutex;
        std::condition_variable mReady;
        std::deque<Batch> mQueue;
        bool mStop = false;
        std::atomic<bool> mFailed{ false };
        std::thread mWriter;

        static U setting(const char* suffix, U fallback, U maximum = 1)
        {
            auto key = std::string("OPENMW_LUA_OPS_") + suffix;
            const char* s = std::getenv(key.c_str());
            if (!s || !*s)
                return fallback;
            char* end = nullptr;
            const auto v = std::strtoull(s, &end, 10);
            return *end || v > maximum ? fallback : v;
        }
        void fail() noexcept
        {
            mActive = mArmed = false;
            std::cerr << "Lua profiler disabled after a recorder error\n";
        }
        static std::string quote(std::string_view name)
        {
            std::string s = "\"";
            // Spreadsheet readers may evaluate formula-like marker or event names.
            if (!name.empty() && std::string_view("=+-@\t\r\n").find(name.front()) != std::string_view::npos)
                s += '\'';
            for (char c : name)
            {
                if (c == '"')
                    s += '"';
                s += c == '\n' || c == '\r' || c == '\0' ? ' ' : c;
            }
            s += '"';
            return s;
        }
        template <class Path>
        Slot* resolve(int index, std::string_view handler, Path&& path)
        {
            const auto i = static_cast<std::size_t>(index);
            if (i >= mCache.size())
                mCache.resize(i + 1, nullptr);
            Script*& script = mCache[i];
            if (!script)
            {
                const auto& resolved = path();
                std::string_view name = resolved;
                auto it = mScripts.find(name);
                if (it == mScripts.end())
                    it = mScripts.try_emplace(std::string(name), name).first;
                script = &it->second;
            }
            if (!mHandlers)
                handler = "*";
            else if (handler.empty())
                handler = "callback";
            Slot* s = script->last;
            if (!s || s->label != handler)
            {
                auto& slots = script->slots;
                auto it = slots.find(handler);
                if (it == slots.end())
                {
                    if (slots.size() >= 256 || handler.size() > 256)
                        handler = "<other>";
                    it = slots.try_emplace(std::string(handler), Slot{ script, std::string(handler) }).first;
                }
                s = script->last = &it->second;
            }
            if (!s->touched)
            {
                mTouched.push_back(s);
                s->touched = true;
            }
            return s;
        }
        void flush(bool final = false)
        {
            if (mBatch.frames.empty())
                return;
            mBatch.dropped = mDropped;
            mBatch.lostFrames = mLostFrames;
            mBatch.segment = mSegment;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                if (mQueue.size() < 8 || (final && mQueue.size() == 8))
                    mQueue.push_back(std::move(mBatch));
                else
                {
                    ++mDropped;
                    mLostFrames += mBatch.frames.size();
                }
            }
            mBatch = Batch{};
            mReady.notify_one();
        }
        void finish(Point now, U heap, bool force)
        {
            if (!mActive || mCurrent)
                return;
            if (mFailed)
            {
                fail();
                return;
            }
            if (force && mTouched.empty() && !mPending.steps && !mPending.full && mPending.mark.empty()
                && !mPending.otherBytes)
            {
                flush(true);
                return;
            }
            for (Slot* s : mTouched)
            {
                if (s->data.ops || s->data.calls || s->data.bytes)
                    mBatch.samples.push_back({ s, s->data });
                s->data = Data{};
                s->touched = false;
            }
            mTouched.clear();
            mPending.number = ++mFrame;
            mPending.duration = ns(now - mLast);
            mPending.elapsed = ns(now - mStart);
            mPending.heap = heap;
            mPending.end = mBatch.samples.size();
            mBatch.frames.push_back(std::move(mPending));
            mPending = Frame{};
            mLast = now;
            if (force || ms(ns(now - mWindow)) >= mInterval || mBatch.frames.size() >= 2048
                || mBatch.samples.size() >= 65536)
            {
                flush(force);
                mWindow = now;
            }
        }
        void start(Point now)
        {
            mStarted = true;
#ifdef _WIN32
            const auto* p = _wgetenv(L"OPENMW_LUA_OPS_LOG");
#else
            const auto* p = std::getenv("OPENMW_LUA_OPS_LOG");
#endif
            if (!p || !*p)
                return;
            mPath = std::filesystem::path(p);
            mTiming = setting("TIMING", 1) != 0;
            mCpu = mTiming && setting("CPU", 1);
            mAlloc = mTiming && setting("ALLOC", 1);
            mDetailed = setting("DETAILED", 0) != 0;
            mHandlers = mDetailed && mTiming && setting("HANDLERS", 1);
            mSeries = mTiming && setting("SERIES", 1);
            mInterval = std::max<U>(100, setting("INTERVAL_MS", 1000, 60000));
            mSpikeOps = setting("SPIKE_OPS", 10000, 1000000000);
            mSpikeMs = setting("SPIKE_MS", 30, 600000);
            mSpikeLuaMs = setting("SPIKE_LUA_MS", 5, 600000);
            mSpikeGcMs = setting("SPIKE_GC_MS", 2, 600000);
            mSpikeKB = setting("SPIKE_KB", 0, 1000000000);
            mSession = static_cast<U>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                                          .count());
            mStart = mLast = mWindow = now;
            mActive = !setting("PAUSED", 0);
            mSegment = mActive ? 1 : 0;
            mWriter = std::thread([this] { writeLoop(); });
            mArmed = true;
        }
        void writeLoop() noexcept;
        void writeMods(const Batch&, std::ostream&) const;
        void writeBatch(const Batch&, std::ostream&, std::ostream&) const;

    public:
        bool detailed() const noexcept { return mDetailed; }
        // Resolve only once per script ID, outside the timed call. Keep local paths private.
        static std::string modName(std::string_view path, std::string_view archive)
        {
            if (path.substr(0, 12) == "scripts/omw/")
                return "core|OpenMW";
            if (path.substr(0, 8) == "scripts/")
                path.remove_prefix(8);
            auto folder = path.substr(0, path.find_first_of("/\\"));
            const bool bsa = archive.substr(0, 5) == "BSA: ";
            if (bsa || archive.substr(0, 5) == "DIR: ")
                archive.remove_prefix(5);
            while (!archive.empty() && (archive.back() == '/' || archive.back() == '\\'))
                archive.remove_suffix(1);
            const auto sep = archive.find_last_of("/\\");
            auto leaf = sep == std::string_view::npos ? archive : archive.substr(sep + 1);
            std::string lower(leaf);
            for (char& ch : lower)
                if (ch >= 'A' && ch <= 'Z')
                    ch = static_cast<char>(ch + ('a' - 'A'));
            if (bsa && !leaf.empty())
                return "archive|" + std::string(leaf);
            if (leaf.empty() || leaf == "." || leaf == ".." || lower == "data files" || lower == "data"
                || lower == "resources" || lower == "vfs" || lower == "openmw" || lower == "mods"
                || lower == "morrowind" || lower == "datafiles" || leaf.back() == ':')
                return "folder|" + std::string(folder);
            return "mod|" + std::string(leaf);
        }
        LuaOpsRecorder() = default;
        LuaOpsRecorder(const LuaOpsRecorder&) = delete;
        LuaOpsRecorder& operator=(const LuaOpsRecorder&) = delete;
        ~LuaOpsRecorder()
        {
            try
            {
                if (mActive)
                    finish(Clock::now(), mHeap, true);
            }
            catch (...)
            {
                fail();
            }
            if (mWriter.joinable())
            {
                {
                    std::lock_guard<std::mutex> lock(mMutex);
                    mStop = true;
                }
                mReady.notify_one();
                mWriter.join();
            }
            if (mDropped)
                std::cerr << "Lua profiler lost " << mLostFrames << " intervals in " << mDropped << " windows\n";
        }
        class CallScope
        {
            LuaOpsRecorder* mOwner = nullptr;
            Context mCtx;

        public:
            template <class Path>
            CallScope(LuaOpsRecorder* owner, int index, std::string_view handler, Path&& path) noexcept
            {
                if (!owner || !owner->mActive || index < 0)
                    return;
                try
                {
                    mCtx.slot = owner->resolve(index, handler, std::forward<Path>(path));
                    mCtx.parent = owner->mCurrent;
                    owner->mCurrent = &mCtx;
                    mOwner = owner;
                    if (owner->mTiming)
                        mCtx.start = Clock::now();
                    if (owner->mCpu)
                        mCtx.before = threadCpu();
                }
                catch (...)
                {
                    owner->fail();
                }
            }
            CallScope(const CallScope&) = delete;
            CallScope& operator=(const CallScope&) = delete;
            ~CallScope() noexcept
            {
                if (!mOwner)
                    return;
                auto* parent = mCtx.parent;
                mOwner->mCurrent = parent;
                if (!mOwner->mTiming)
                    return;
                auto& d = mCtx.slot->data;
                if (mOwner->mCpu)
                {
                    const auto after = threadCpu();
                    const auto& before = mCtx.before;
                    const U time = delta(after.time, before.time), cycles = delta(after.cycles, before.cycles);
                    if (!before.valid || !after.valid || mCtx.cpuError || after.time < before.time
                        || after.cycles < before.cycles)
                    {
                        ++d.failed;
                        if (parent)
                            parent->cpuError = true;
                    }
                    else
                    {
                        d.cpu += delta(time, mCtx.nestedCpu);
                        d.cycles += delta(cycles, mCtx.nestedCycles);
                        if (parent)
                        {
                            parent->nestedCpu += time;
                            parent->nestedCycles += cycles;
                        }
                    }
                }
                const U elapsed = ns(Clock::now() - mCtx.start);
                if (parent)
                    parent->nestedNs += elapsed;
                const U own = delta(elapsed, mCtx.nestedNs);
                d.wall += own;
                ++d.calls;
                d.longest = std::max(d.longest, own);
            }
        };
        void record(U count) noexcept
        {
            if (mCurrent)
                mCurrent->slot->data.ops += count;
        }
        // Successful positive growth only. No clock, lookup or allocation in this path.
        void allocation(std::size_t oldSize, std::size_t newSize) noexcept
        {
            if (!mActive || !mAlloc || newSize <= oldSize)
                return;
            if (!mCurrent)
            {
                if (!mDetailed)
                    return;
                mPending.otherBytes += newSize - oldSize;
                return;
            }
            auto& d = mCurrent->slot->data;
            d.bytes += newSize - oldSize;
            ++d.growths;
        }
        template <class Fn>
        int collect(bool full, Fn&& fn)
        {
            if (!mActive || !mDetailed || !mTiming)
                return fn();
            const auto begin = Clock::now();
            const int result = fn();
            mPending.gc += ns(Clock::now() - begin);
            if (full)
                ++mPending.full;
            else
                ++mPending.steps;
            return result;
        }
        void invalidateLookup() noexcept { std::fill(mCache.begin(), mCache.end(), nullptr); }
        void frame(U heap) noexcept
        {
            try
            {
                mHeap = heap;
                if (!mStarted)
                    start(Clock::now());
                else if (mActive)
                    finish(Clock::now(), heap, false);
            }
            catch (...)
            {
                fail();
            }
        }
        std::string command(const std::string& cmd, U heap)
        {
            if (cmd != "luaprof" && cmd != "luaprof status" && cmd != "luaprof mark"
                && cmd.rfind("luaprof mark ", 0) != 0)
                return {};
            if (!mArmed || mFailed)
                return "Lua profiler unavailable. Check launcher, settings and output path.";
            if (mCurrent)
                return "Lua profiler is busy. Try again.";
            try
            {
                if (cmd == "luaprof")
                {
                    if (mActive)
                    {
                        finish(Clock::now(), heap, true);
                        mActive = false;
                    }
                    else
                    {
                        mWindow = mLast = Clock::now();
                        mActive = true;
                        ++mSegment;
                    }
                }
                else if (cmd.rfind("luaprof mark", 0) == 0)
                {
                    if (!mDetailed)
                        return "Markers require detailed mode.";
                    if (!mActive)
                        return "Lua profiler paused. Use luaprof to resume.";
                    if (!mPending.mark.empty())
                        mPending.mark += " / ";
                    mPending.mark += cmd.size() > 13 ? cmd.substr(13, 100) : "marker";
                    mPending.mark.resize(std::min<std::size_t>(mPending.mark.size(), 256));
                    return "Lua profiler marker added.";
                }
                return std::string("Lua profiler ") + (mActive ? "recording" : "paused") + " | segment "
                    + std::to_string(mSegment) + " | updates " + std::to_string(mFrame);
            }
            catch (...)
            {
                fail();
                return "Lua profiler recorder error.";
            }
        }

    private:
        U mHeap = 0;
    };
}
