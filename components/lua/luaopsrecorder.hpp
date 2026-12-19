// OpenMW Lua operations and exclusive callback wall-time recorder (v2).
#pragma once

#include <algorithm>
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
#include <sstream>
#include <string>
#include <string_view>
#include <stdexcept>
#include <utility>
#include <thread>
#include <vector>
#include <atomic>

namespace LuaUtil
{
    class LuaOpsRecorder
    {
        using Clock = std::chrono::steady_clock;
        using Count = std::uint64_t;
        struct Slot
        {
            std::string name;
            Count frame = 0, window = 0, peak = 0, peakFrame = 0;
            // Time in nanoseconds, charged exclusively to the innermost attributed call.
            Count frameTime = 0, windowTime = 0, peakTime = 0, peakTimeFrame = 0;
            Count frameCalls = 0, windowCalls = 0, frameCallPeak = 0, callPeak = 0, callPeakFrame = 0;
        };
        struct Batch { std::string summary, spikes; };

        bool mStarted = false, mEnabled = false, mTiming = false;
        struct TimingContext
        {
            Clock::time_point start;
            Clock::duration children{};
            TimingContext* parent = nullptr;
        };
        TimingContext* mCurrentCall = nullptr;
        std::atomic<bool> mWriterFailed{false};
        std::filesystem::path mPath;
        std::thread mWriter;
        std::mutex mMutex;
        std::condition_variable mReady;
        std::deque<Batch> mQueue;
        bool mStop = false;
        Count mDropped = 0, mDroppedSpikes = 0;
        std::map<std::string, Slot, std::less<>> mSlots;
        std::vector<Slot*> mLookup, mTouched, mWindowSlots;
        std::string mSpikes;
        Clock::time_point mStart, mLast, mWindowStart;
        Count mSession = 0, mFrame = 0, mFrames = 0, mTotal = 0, mPeak = 0, mPeakFrame = 0;
        double mMaxFrameMs = 0;
        Count mTotalTime = 0, mPeakTime = 0, mPeakTimeFrame = 0;
        Count mTotalCalls = 0, mCallPeak = 0, mCallPeakFrame = 0, mWindowSpikeFrames = 0;
        Count mInterval = 1000, mSpikeOps = 50000, mSpikeMs = 50, mSpikeLuaMs = 5;

        static Count setting(const char* key, Count fallback, Count minimum, Count maximum)
        {
            const char* s = std::getenv(key);
            if (!s || !*s) return fallback;
            char* end = nullptr;
            const auto n = std::strtoull(s, &end, 10);
            return *end || n < minimum || n > maximum ? fallback : n;
        }
        static double ms(Clock::duration d)
        {
            return std::chrono::duration<double, std::milli>(d).count();
        }
        static double nsToMs(Count ns) { return ns / 1000000.0; }
        template<class Path>
        Slot* lookup(int index, Path&& path)
        {
            const auto i = static_cast<std::size_t>(index);
            if (i >= mLookup.size()) mLookup.resize(i + 1, nullptr);
            Slot*& slot = mLookup[i];
            if (!slot)
            {
                const auto& resolvedPath = path();
                const std::string_view name = resolvedPath;
                auto it = mSlots.find(name);
                if (it == mSlots.end())
                {
                    std::string key(name);
                    it = mSlots.try_emplace(key, Slot{key}).first;
                }
                slot = &it->second;
            }
            return slot;
        }
        void touch(Slot* slot)
        {
            if (!slot->frame && !slot->frameCalls) mTouched.push_back(slot);
        }
        static std::string quote(const std::string& value)
        {
            std::string s = "\"";
            for (char c : value) {
                if (c == '"') s += '"';
                s += c;
            }
            return s + '"';
        }
        void fail() noexcept
        {
            mEnabled = false;
            std::cerr << "Lua ops recorder disabled after an error\n";
        }
        void writer() noexcept
        {
            try
            {
                auto spikePath = mPath;
                spikePath.replace_filename(mPath.stem().native() +
                    std::filesystem::path("_spikes.csv").native());
                // Never silently overwrite a previous capture.
                if (std::filesystem::exists(mPath) || std::filesystem::exists(spikePath))
                    throw std::runtime_error("output already exists");
                std::ofstream summary(mPath), spikes(spikePath);
                if (!summary || !spikes) throw std::runtime_error("cannot open output");
                summary << "session_unix_ms,elapsed_ms,window_ms,frames,max_frame_ms,script,observed_ops,ops_per_second,peak_frame_ops,peak_frame,dropped_windows,dropped_spike_frames,timing_enabled,script_time_ms,script_ms_per_second,peak_frame_script_ms,peak_script_time_frame,calls,peak_call_ms,peak_call_frame\n";
                spikes << "session_unix_ms,elapsed_ms,frame,frame_ms,total_frame_ops,script,frame_ops,timing_enabled,total_script_ms,script_ms,calls,peak_call_ms\n";
                summary.flush(); spikes.flush();
                for (;;)
                {
                    Batch batch;
                    {
                        std::unique_lock<std::mutex> lock(mMutex);
                        mReady.wait(lock, [&]{ return mStop || !mQueue.empty(); });
                        if (mQueue.empty()) break;
                        batch = std::move(mQueue.front());
                        mQueue.pop_front();
                    }
                    summary << batch.summary;
                    spikes << batch.spikes;
                    summary.flush(); spikes.flush();
                    if (!summary || !spikes) throw std::runtime_error("write failed");
                }
            }
            catch (const std::exception& e)
            {
                mWriterFailed = true;
                std::cerr << "Lua ops recorder: " << e.what() << '\n';
            }
            catch (...) { mWriterFailed = true; }
        }
        void start()
        {
            mStarted = true;
            const char* path = std::getenv("OPENMW_LUA_OPS_LOG");
            if (!path || !*path) return;
#ifdef _WIN32
            const wchar_t* widePath = _wgetenv(L"OPENMW_LUA_OPS_LOG");
            mPath = widePath ? std::filesystem::path(widePath) : std::filesystem::path(path);
#else
            mPath = std::filesystem::path(path);
#endif
            mInterval = setting("OPENMW_LUA_OPS_INTERVAL_MS", 1000, 100, 60000);
            mSpikeOps = setting("OPENMW_LUA_OPS_SPIKE_OPS", 50000, 0, 1000000000);
            mSpikeMs = setting("OPENMW_LUA_OPS_SPIKE_MS", 50, 0, 600000);
            mTiming = setting("OPENMW_LUA_OPS_TIMING", 1, 0, 1) != 0;
            mSpikeLuaMs = setting("OPENMW_LUA_OPS_SPIKE_LUA_MS", 5, 0, 600000);
            mSession = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            mStart = mLast = mWindowStart = Clock::now();
            mWriter = std::thread([this]{ writer(); });
            mEnabled = true;
        }
        void emit(Clock::time_point now, bool final = false)
        {
            if (!mFrames) return;
            const double duration = std::max(0.001, ms(now - mWindowStart));
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out.precision(12);
            const auto row = [&](const std::string& name, Count ops, Count peak, Count peakFrame,
                                 Count time, Count peakTime, Count timeFrame, Count calls, Count callPeak, Count callFrame)
            {
                out << mSession << ',' << ms(now - mStart) << ',' << duration << ',' << mFrames
                    << ',' << mMaxFrameMs << ',' << quote(name) << ',' << ops << ','
                    << ops * 1000.0 / duration << ',' << peak << ',' << peakFrame << ','
                    << mDropped << ',' << mDroppedSpikes << ',' << mTiming << ',' << nsToMs(time)
                    << ',' << nsToMs(time) * 1000.0 / duration << ',' << nsToMs(peakTime) << ','
                    << timeFrame << ',' << calls << ',' << nsToMs(callPeak) << ',' << callFrame << '\n';
            };
            row("<all scripts>", mTotal, mPeak, mPeakFrame, mTotalTime, mPeakTime, mPeakTimeFrame,
                mTotalCalls, mCallPeak, mCallPeakFrame);
            for (Slot* s : mWindowSlots)
            {
                row(s->name, s->window, s->peak, s->peakFrame, s->windowTime, s->peakTime,
                    s->peakTimeFrame, s->windowCalls, s->callPeak, s->callPeakFrame);
                s->windowTime = s->peakTime = s->peakTimeFrame = 0;
                s->windowCalls = s->callPeak = s->callPeakFrame = 0;
                s->window = s->peak = s->peakFrame = 0;
            }
            Batch batch{out.str(), std::move(mSpikes)};
            mSpikes.clear();
            {
                // Only the writer performs file I/O, never the Lua thread.
                std::lock_guard<std::mutex> lock(mMutex);
                if (final || mQueue.size() < 8) mQueue.push_back(std::move(batch));
                else { ++mDropped; mDroppedSpikes += mWindowSpikeFrames; }
            }
            mReady.notify_one();
            mWindowSlots.clear();
            mFrames = mTotal = mPeak = mPeakFrame = 0;
            mMaxFrameMs = 0;
            mTotalTime = mPeakTime = mPeakTimeFrame = 0;
            mTotalCalls = mCallPeak = mCallPeakFrame = mWindowSpikeFrames = 0;
            mWindowStart = now;
        }
        void finish(Clock::time_point now)
        {
            const double frameMs = ms(now - mLast);
            mLast = now;
            ++mFrame; ++mFrames;
            mMaxFrameMs = std::max(mMaxFrameMs, frameMs);
            Count total = 0, time = 0, calls = 0, maxCall = 0;
            bool spike = mSpikeMs && frameMs >= mSpikeMs;
            for (Slot* s : mTouched)
            {
                total += s->frame;
                if (!s->window && !s->windowCalls) mWindowSlots.push_back(s);
                time += s->frameTime;
                calls += s->frameCalls;
                maxCall = std::max(maxCall, s->frameCallPeak);
                s->windowTime += s->frameTime;
                s->windowCalls += s->frameCalls;
                if (s->frameTime > s->peakTime) { s->peakTime = s->frameTime; s->peakTimeFrame = mFrame; }
                if (s->frameCallPeak > s->callPeak) { s->callPeak = s->frameCallPeak; s->callPeakFrame = mFrame; }
                s->window += s->frame;
                if (s->frame > s->peak) { s->peak = s->frame; s->peakFrame = mFrame; }
                if (mSpikeOps && s->frame >= mSpikeOps) spike = true;
            }
            mTotal += total;
            mTotalTime += time;
            mTotalCalls += calls;
            if (time > mPeakTime) { mPeakTime = time; mPeakTimeFrame = mFrame; }
            if (maxCall > mCallPeak) { mCallPeak = maxCall; mCallPeakFrame = mFrame; }
            if (mTiming && mSpikeLuaMs && nsToMs(time) >= mSpikeLuaMs) spike = true;
            if (total > mPeak) { mPeak = total; mPeakFrame = mFrame; }
            if (spike)
            {
                // Cap burst memory even when all intervals are being captured.
                if (mSpikes.size() < 4 * 1024 * 1024)
                {
                    std::ostringstream out;
                    out.imbue(std::locale::classic());
                    out.precision(12);
                    const auto row = [&](const std::string& name, Count ops, Count scriptTime, Count scriptCalls, Count callPeak)
                    {
                        out << mSession << ',' << ms(now - mStart) << ',' << mFrame << ','
                            << frameMs << ',' << total << ',' << quote(name) << ',' << ops << ','
                            << mTiming << ',' << nsToMs(time) << ',' << nsToMs(scriptTime)
                            << ',' << scriptCalls << ',' << nsToMs(callPeak) << '\n';
                    };
                    row("<all scripts>", total, time, calls, maxCall);
                    for (const Slot* s : mTouched) row(s->name, s->frame, s->frameTime, s->frameCalls, s->frameCallPeak);
                    auto rows = out.str();
                    if (rows.size() <= 4 * 1024 * 1024 - mSpikes.size())
                    { mSpikes += rows; ++mWindowSpikeFrames; }
                    else ++mDroppedSpikes;
                }
                else ++mDroppedSpikes;
            }
            for (Slot* s : mTouched)
                s->frame = s->frameTime = s->frameCalls = s->frameCallPeak = 0;
            mTouched.clear();
            // Resolve script IDs once per interval between engine updates:
            // indices may be reused after a configuration reload.
            std::fill(mLookup.begin(), mLookup.end(), nullptr);
            if (ms(now - mWindowStart) >= mInterval) emit(now);
        }
    public:
        LuaOpsRecorder() = default;
        LuaOpsRecorder(const LuaOpsRecorder&) = delete;
        LuaOpsRecorder& operator=(const LuaOpsRecorder&) = delete;
        ~LuaOpsRecorder()
        {
            try
            {
                if (mEnabled && !mWriterFailed)
                {
                    const auto now = Clock::now();
                    if (!mTouched.empty()) finish(now);
                    emit(now, true);
                }
            }
            catch (...) { fail(); }
            if (mWriter.joinable())
            {
                {
                    std::lock_guard<std::mutex> lock(mMutex);
                    mStop = true;
                }
                mReady.notify_one();
                mWriter.join();
            }
            if (mDropped || mDroppedSpikes)
                std::cerr << "Lua ops recorder dropped windows=" << mDropped
                          << ", spike frames=" << mDroppedSpikes << '\n';
        }
        // Scope around LuaUtil::call(ScriptId, ...). Includes synchronous native API work
        // and subtracts nested attributed calls, so cross-script reentry is not counted twice.
        // When disabled, no clock reads, allocations or path resolution are performed.
        class CallScope
        {
            LuaOpsRecorder* mRecorder = nullptr;
            Slot* mSlot = nullptr;
            TimingContext mContext;
        public:
            template<class Path>
            CallScope(LuaOpsRecorder* recorder, int index, Path&& path) noexcept
            {
                if (!recorder || !recorder->mEnabled || !recorder->mTiming || index < 0) return;
                try
                {
                    mSlot = recorder->lookup(index, std::forward<Path>(path));
                    mContext.parent = recorder->mCurrentCall;
                    mContext.start = Clock::now();
                    recorder->mCurrentCall = &mContext;
                    mRecorder = recorder;
                }
                catch (...) { recorder->fail(); }
            }
            CallScope(const CallScope&) = delete;
            CallScope& operator=(const CallScope&) = delete;
            ~CallScope() noexcept
            {
                if (!mRecorder) return;
                const auto elapsed = Clock::now() - mContext.start;
                mRecorder->mCurrentCall = mContext.parent;
                if (mContext.parent) mContext.parent->children += elapsed;
                if (!mRecorder->mEnabled) return;
                const auto own = std::max(Clock::duration::zero(), elapsed - mContext.children);
                const auto ns = static_cast<Count>(std::chrono::duration_cast<std::chrono::nanoseconds>(own).count());
                try
                {
                    mRecorder->touch(mSlot);
                    mSlot->frameTime += ns;
                    ++mSlot->frameCalls;
                    mSlot->frameCallPeak = std::max(mSlot->frameCallPeak, ns);
                }
                catch (...) { mRecorder->fail(); }
            }
        };
        void invalidateLookup() noexcept { std::fill(mLookup.begin(), mLookup.end(), nullptr); }
        // Called by the existing engine instruction hook.
        template<class Path>
        void record(int index, Count count, Path&& path) noexcept
        {
            if (!mEnabled || index < 0 || !count) return;
            try
            {
                Slot* slot = lookup(index, std::forward<Path>(path));
                touch(slot);
                slot->frame += count;
            }
            catch (...) { fail(); }
        }
        // One boundary per LuaManager update (not a GPU presentation timestamp).
        void frame() noexcept
        {
            try
            {
                if (!mStarted) { start(); return; }
                if (!mEnabled) return;
                if (mWriterFailed) { mEnabled = false; return; }
                // Do not split an in-flight callback across update boundaries.
                if (!mCurrentCall) finish(Clock::now());
            }
            catch (...) { fail(); }
        }
    };
}
