// Include once at the end of luastate.cpp. Keep platform headers out of luastate.hpp.
#include <iomanip>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif

namespace LuaUtil
{
    LuaOpsRecorder::Cpu LuaOpsRecorder::threadCpu() noexcept
    {
#ifdef _WIN32
        FILETIME created{}, exited{}, kernel{}, user{};
        ULONG64 cycles = 0;
        HANDLE thread = GetCurrentThread();
        if (!GetThreadTimes(thread, &created, &exited, &kernel, &user) || !QueryThreadCycleTime(thread, &cycles))
            return {};
        const auto ticks = [](const FILETIME& t) { return (static_cast<U>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
        return { (ticks(kernel) + ticks(user)) * 100, cycles, true };
#elif defined(CLOCK_THREAD_CPUTIME_ID)
        timespec t{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t))
            return {};
        return { static_cast<U>(t.tv_sec) * 1000000000ULL + static_cast<U>(t.tv_nsec), 0, true };
#else
        return {};
#endif
    }

    void LuaOpsRecorder::writeLoop() noexcept
    {
        try
        {
            auto spike = mPath;
            spike.replace_filename(mPath.stem().native() + std::filesystem::path("_spikes.csv").native());
            if (std::filesystem::exists(mPath) || (mDetailed && std::filesystem::exists(spike)))
                throw std::runtime_error("output already exists");
            std::ofstream out(mPath), log;
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out.imbue(std::locale::classic());
            out.precision(15);
            if (!mDetailed)
            {
                out << "session_unix_ms,segment,first_update,updates,recorded_ns,mod_key,cpu_ns,cycles,wall_ns,"
                       "allocated_bytes,observed_ops,wall_series_ns,cpu_failures,dropped_windows,dropped_updates,"
                       "cpu_enabled,alloc_enabled,timing_enabled,series_enabled\n";
            }
            else
            {
                log.open(spike);
                log.exceptions(std::ios::badbit | std::ios::failbit);
                log.imbue(std::locale::classic());
                log.precision(15);
                out << "session_unix_ms,elapsed_ms,window_ms,frames,max_frame_ms,script,observed_ops,ops_per_second,"
                       "peak_frame_ops,peak_frame,dropped_windows,dropped_spike_frames,timing_enabled,script_time_ms,"
                       "script_ms_per_second,peak_frame_script_ms,peak_script_time_frame,calls,peak_call_ms,peak_call_"
                       "frame,"
                       "kind,handler,segment,first_frame,cpu_enabled,cpu_ms,cycles,cpu_failures,alloc_enabled,"
                       "allocated_"
                       "bytes,"
                       "growths,gc_ms,gc_steps,gc_full,heap_bytes,unattributed_growth_bytes,dropped_frames,wall_series_"
                       "ns,"
                       "interval_series_ns,gc_series_ns\n";
                log << "session_unix_ms,elapsed_ms,frame,frame_ms,total_frame_ops,script,frame_ops,timing_enabled,"
                       "total_script_ms,script_ms,calls,peak_call_ms,kind,handler,segment,cpu_ms,cycles,cpu_failures,"
                       "allocated_bytes,growths,gc_ms,gc_steps,gc_full,heap_bytes,unattributed_growth_bytes,reason,"
                       "marker\n";
            }
            out.flush();
            if (mDetailed)
                log.flush();
            for (;;)
            {
                Batch batch;
                {
                    std::unique_lock<std::mutex> lock(mMutex);
                    mReady.wait(lock, [&] { return mStop || !mQueue.empty(); });
                    if (mQueue.empty())
                        break;
                    batch = std::move(mQueue.front());
                    mQueue.pop_front();
                }
                if (mDetailed)
                    writeBatch(batch, out, log);
                else
                    writeMods(batch, out);
                out.flush();
                if (mDetailed)
                    log.flush();
            }
        }
        catch (const std::exception& e)
        {
            mFailed = true;
            std::cerr << "Lua profiler writer: " << e.what() << '\n';
        }
        catch (...)
        {
            mFailed = true;
        }
    }

    // One cached slot per mod. The writer aggregates complete intervals before calculating peaks.
    void LuaOpsRecorder::writeMods(const Batch& b, std::ostream& out) const
    {
        std::map<const Script*, Stats> mods;
        U duration = 0;
        std::size_t start = 0;
        for (std::size_t i = 0; i < b.frames.size(); ++i)
        {
            const auto& f = b.frames[i];
            duration += f.duration;
            for (; start < f.end; ++start)
            {
                const auto& sample = b.samples[start];
                mods[sample.slot->owner].merge(sample.data, f.number, i, mSeries);
            }
        }
        auto row = [&](std::string_view name, const Stats& stats) {
            const auto& d = stats.sum;
            out << mSession << ',' << b.segment << ',' << b.frames.front().number << ',' << b.frames.size() << ','
                << duration << ',' << quote(name) << ',' << d.cpu << ',' << d.cycles << ',' << d.wall << ',' << d.bytes
                << ',' << d.ops << ',';
            if (mSeries && !stats.series.empty())
                for (std::size_t i = 0; i < b.frames.size(); ++i)
                    out << (i ? " " : "") << (i < stats.series.size() ? stats.series[i] : 0);
            out << ',' << d.failed << ',' << b.dropped << ',' << b.lostFrames << ',' << mCpu << ',' << mAlloc << ','
                << mTiming << ',' << mSeries << '\n';
        };
        // Include idle windows so averages and percentile denominators remain correct.
        row("<window>", Stats{});
        for (const auto& [mod, stats] : mods)
            row(mod->name, stats);
    }

    void LuaOpsRecorder::writeBatch(const Batch& b, std::ostream& out, std::ostream& log) const
    {
        std::map<const Script*, Stats> scripts;
        std::map<const Slot*, Stats> handlers;
        std::map<const Script*, Data> frameData;
        Stats all;
        U duration = 0, longest = 0, gc = 0, steps = 0, full = 0, other = 0;
        std::size_t begin = 0;
        for (std::size_t i = 0; i < b.frames.size(); ++i)
        {
            const auto& f = b.frames[i];
            duration += f.duration;
            longest = std::max(longest, f.duration);
            gc += f.gc;
            steps += f.steps;
            full += f.full;
            other += f.otherBytes;
            Data total;
            frameData.clear();
            for (auto j = begin; j < f.end; ++j)
            {
                const auto& sample = b.samples[j];
                total.add(sample.data);
                frameData[sample.slot->owner].add(sample.data);
                if (mHandlers)
                    handlers[sample.slot].merge(sample.data, f.number, i, false);
            }
            all.merge(total, f.number, i, mSeries);
            bool ops = false, memory = false;
            for (const auto& [script, d] : frameData)
            {
                scripts[script].merge(d, f.number, i, mSeries);
                if (mSpikeOps && d.ops >= mSpikeOps)
                    ops = true;
                if (mSpikeKB && d.bytes >= mSpikeKB * 1024)
                    memory = true;
            }
            std::string flags;
            if (ops)
                flags += "ops ";
            if (mSpikeMs && ms(f.duration) >= mSpikeMs)
                flags += "interval ";
            if (mSpikeLuaMs && ms(total.wall) >= mSpikeLuaMs)
                flags += "lua ";
            if (mSpikeGcMs && ms(f.gc) >= mSpikeGcMs)
                flags += "gc ";
            if (memory)
                flags += "growth ";
            if (!f.mark.empty())
                flags += "marker ";
            if (!flags.empty())
            {
                flags.pop_back();
                auto row = [&](const char* kind, std::string_view name, std::string_view label, const Data& d) {
                    log << mSession << ',' << ms(f.elapsed) << ',' << f.number << ',' << ms(f.duration) << ','
                        << total.ops << ',' << quote(name) << ',' << d.ops << ',' << mTiming << ',' << ms(total.wall)
                        << ',' << ms(d.wall) << ',' << d.calls << ',' << ms(d.longest) << ',' << kind << ','
                        << quote(label) << ',' << b.segment << ',' << ms(d.cpu) << ',' << d.cycles << ',' << d.failed
                        << ',' << d.bytes << ',' << d.growths << ',' << ms(f.gc) << ',' << f.steps << ',' << f.full
                        << ',' << f.heap << ',' << f.otherBytes << ',' << flags << ',' << quote(f.mark) << '\n';
                };
                row("total", "<all scripts>", "", total);
                for (const auto& [s, d] : frameData)
                    row("script", s->name, "", d);
                if (mHandlers)
                    for (auto j = begin; j < f.end; ++j)
                    {
                        const auto& sample = b.samples[j];
                        row("handler", sample.slot->owner->name, sample.slot->label, sample.data);
                    }
            }
            begin = f.end;
        }
        const auto& last = b.frames.back();
        const auto window = std::max(0.000001, ms(duration));
        auto row = [&](const char* kind, std::string_view name, std::string_view label, const Stats& s) {
            const auto& d = s.sum;
            out << mSession << ',' << ms(last.elapsed) << ',' << window << ',' << b.frames.size() << ',' << ms(longest)
                << ',' << quote(name) << ',' << d.ops << ',' << static_cast<double>(d.ops) * 1000. / window << ','
                << s.peakOps << ',' << s.opsFrame << ',' << b.dropped << ",0," << mTiming << ',' << ms(d.wall) << ','
                << ms(d.wall) * 1000. / window << ',' << ms(s.peakWall) << ',' << s.wallFrame << ',' << d.calls << ','
                << ms(d.longest) << ',' << s.callFrame << ',' << kind << ',' << quote(label) << ',' << b.segment << ','
                << b.frames.front().number << ',' << mCpu << ',' << ms(d.cpu) << ',' << d.cycles << ',' << d.failed
                << ',' << mAlloc << ',' << d.bytes << ',' << d.growths << ',' << ms(gc) << ',' << steps << ',' << full
                << ',' << last.heap << ',' << other << ',' << b.lostFrames << ',';
            if (mSeries && !s.series.empty())
                for (std::size_t i = 0; i < b.frames.size(); ++i)
                    out << (i ? " " : "") << (i < s.series.size() ? s.series[i] : 0);
            out << ',';
            if (mSeries && &s == &all)
                for (std::size_t i = 0; i < b.frames.size(); ++i)
                    out << (i ? " " : "") << b.frames[i].duration;
            out << ',';
            if (mSeries && &s == &all)
                for (std::size_t i = 0; i < b.frames.size(); ++i)
                    out << (i ? " " : "") << b.frames[i].gc;
            out << '\n';
        };
        row("total", "<all scripts>", "", all);
        for (const auto& [s, stats] : scripts)
            row("script", s->name, "", stats);
        for (const auto& [s, stats] : handlers)
            row("handler", s->owner->name, s->label, stats);
    }
}
