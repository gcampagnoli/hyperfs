// Cortesia verso le applicazioni. Il demone guarda gli eventi del volume (telemetria): se altri processi hanno
// fatto almeno `busy_events` operazioni negli ultimi `window_ms`, sospende il lavoro fra un lotto e l'altro finche'
// il volume non torna tranquillo (o per al massimo `max_wait_s`, per non restare senza progressi). In piu' lavora con
// priorita' CPU/I/O minima. Non scrive nulla sul volume (a differenza di una sonda di latenza, che disturberebbe).
#pragma once
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include "hyperfs_ctl.hpp"

namespace hfs {

class Throttle {
public:
    // mnt: punto di montaggio; enabled=false: nessuna cortesia (nessuna priorita' ridotta, nessuna sospensione).
    Throttle(const std::string& mnt, bool enabled) : on_(enabled) {
        if (!on_) return;
        ctl_ = std::make_unique<Control>(mnt);
        was_on_ = ctl_->info().telemetry;
        if (!was_on_) ctl_->telemetry(true);
        since_ = ctl_->info().ev_next;
        setpriority(PRIO_PROCESS, 0, 19);
        syscall(SYS_ioprio_set, 1 /*IOPRIO_WHO_PROCESS*/, 0, (3 << 13) /*IOPRIO_CLASS_IDLE*/);
        sched_param sp{};
        sched_setscheduler(0, SCHED_IDLE, &sp);
    }
    ~Throttle() { if (on_ && !was_on_) try { ctl_->telemetry(false); } catch (...) {} }
    Throttle(const Throttle&) = delete;
    Throttle& operator=(const Throttle&) = delete;

    // Da chiamare fra un lotto di lavoro e il successivo.
    void checkpoint() {
        if (on_tick) on_tick();             // chiamata a ogni lotto, anche senza cortesia
        if (!on_) return;
        auto t0 = Clock::now();
        if (!busy()) { in_episode_ = false; return; }
        if (!in_episode_) {
            in_episode_ = true;
            episodes_++;
            if (verbose_) { printf("hyperfsd: SOSPESO t=%llu (applicazioni attive sul volume)\n", (unsigned long long)mono_ns()); fflush(stdout); }
        }
        while (std::chrono::duration<double>(Clock::now() - t0).count() < max_wait_s_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            suspended_ms_ += 50;
            if (on_tick) on_tick();
            if (!busy()) { if (verbose_) { printf("hyperfsd: RIPRESO t=%llu\n", (unsigned long long)mono_ns()); fflush(stdout); } in_episode_ = false; return; }
        }
        // limite di attesa raggiunto: lascia passare un lotto
    }

    std::function<void()> on_tick;
    static uint64_t mono_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    uint64_t episodes() const { return episodes_; }
    uint64_t suspended_ms() const { return suspended_ms_; }
    bool enabled() const { return on_; }
    bool verbose_ = true;
    double max_wait_s_ = 5.0;
    unsigned busy_events = 10, window_ms = 500;

private:
    using Clock = std::chrono::steady_clock;
    bool on_, was_on_ = false, in_episode_ = false;
    std::unique_ptr<Control> ctl_;
    uint64_t since_ = 0, episodes_ = 0, suspended_ms_ = 0;
    std::deque<uint64_t> recent_;           // istanti (ns) degli eventi di altri processi

    bool busy() {
        for (;;) {
            auto v = ctl_->events(since_, 1024);
            for (auto& e : v) if (e.pid != (uint32_t)getpid()) recent_.push_back(e.ns);
            if (v.size() < 1024) break;
        }
        uint64_t now = mono_ns(), win = (uint64_t)window_ms * 1000000ULL;
        while (!recent_.empty() && now - recent_.front() > win) recent_.pop_front();
        return recent_.size() >= busy_events;
    }
};

} // namespace hfs
