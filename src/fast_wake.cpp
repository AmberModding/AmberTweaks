// The game hands work to its other cores one small task at a time (the pose of one creature, one
// particle effect) and makes a system call to wake a thread for each, even if none is asleep. Here
// only a sleeping thread is woken, and a thread that runs out of work looks for more for a moment
// before it falls asleep, as the next task of the frame is usually on its way.
//
// The fields of the game's events keep their meaning, so its own functions go on working with them.
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>

#include "tweak.h"

namespace {

struct Event {
    void** vtable;
    uint8_t stats[9];
    bool manualReset;
    int32_t triggered;  // 1 = for one thread, 2 = for all of them
    int32_t waiting;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
};
static_assert(offsetof(Event, manualReset) == 17 && offsetof(Event, triggered) == 20 && offsetof(Event, waiting) == 24);
static_assert(offsetof(Event, mutex) == 28 && offsetof(Event, cond) == 68);

using TriggerFn = void (*)(Event*);
using WaitFn = bool (*)(Event*, uint32_t, bool);

TriggerFn gTrigger;
WaitFn gWait;
std::atomic<bool> gOn{false};

constexpr uint64_t kSpinMicroseconds = 50;
uint64_t gSpin;                   // the same in ticks of the counter
int gMaxSpinners;
std::atomic<int> gSpinners{0};
thread_local int tLuck = 8;       // 0..16: how often looking for work has paid off lately
thread_local uint32_t tWaits = 0;

uint64_t Now() {
    uint64_t t;
    asm volatile("mrs %0, cntvct_el0" : "=r"(t));
    return t;
}

uint64_t Frequency() {
    uint64_t f;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}

void Trigger(Event* e) {
    if (!gOn.load(std::memory_order_relaxed)) return gTrigger(e);
    pthread_mutex_lock(&e->mutex);
    __atomic_store_n(&e->triggered, e->manualReset ? 2 : 1, __ATOMIC_RELEASE);
    const int asleep = e->waiting;
    // Under the lock: the event may be gone as soon as its owner has seen the trigger.
    if (asleep > 0) e->manualReset ? pthread_cond_broadcast(&e->cond) : pthread_cond_signal(&e->cond);
    pthread_mutex_unlock(&e->mutex);
}

bool Take(Event* e) {
    pthread_mutex_lock(&e->mutex);
    const int triggered = e->triggered;
    if (triggered == 1) e->triggered = 0;
    pthread_mutex_unlock(&e->mutex);
    return triggered != 0;
}

bool Wait(Event* e, uint32_t ms, bool ignoreIdle) {
    if (!gOn.load(std::memory_order_relaxed) || ms != UINT32_MAX) return gWait(e, ms, ignoreIdle);
    if (__atomic_load_n(&e->triggered, __ATOMIC_ACQUIRE) && Take(e)) return true;
    // A thread that waits for the next frame, not the next task, only tries now and then.
    if (tLuck < 4 && ++tWaits % 16) return gWait(e, ms, ignoreIdle);
    if (gSpinners.fetch_add(1, std::memory_order_relaxed) < gMaxSpinners) {
        for (const uint64_t end = Now() + gSpin; Now() < end;) {
            for (int i = 0; i < 8; ++i) asm volatile("yield");
            if (__atomic_load_n(&e->triggered, __ATOMIC_ACQUIRE) && Take(e)) {
                gSpinners.fetch_sub(1, std::memory_order_relaxed);
                if (tLuck < 16) ++tLuck;
                return true;
            }
        }
        if (tLuck > 0) --tLuck;
    }
    gSpinners.fetch_sub(1, std::memory_order_relaxed);
    return gWait(e, ms, ignoreIdle);
}

bool Replace(void** slot, void* expected, void* with) {
    if (*slot != expected) return false;
    const uintptr_t page = static_cast<uintptr_t>(getpagesize()), at = reinterpret_cast<uintptr_t>(slot) & ~(page - 1);
    if (mprotect(reinterpret_cast<void*>(at), page, PROT_READ | PROT_WRITE) != 0) return false;
    __atomic_store_n(slot, with, __ATOMIC_RELEASE);
    mprotect(reinterpret_cast<void*>(at), page, PROT_READ);
    return true;
}

bool Install() {
    void** table = Symbol<void**>("_ZTV13FPThreadEvent");
    gTrigger = Symbol<TriggerFn>("_ZN13FPThreadEvent7TriggerEv");
    gWait = Symbol<WaitFn>("_ZN13FPThreadEvent4WaitEjb");
    if (!table || !gTrigger || !gWait) return false;
    gSpin = Frequency() * kSpinMicroseconds / 1000000;
    gMaxSpinners = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)) / 2;
    return Replace(table + 4, reinterpret_cast<void*>(gTrigger), reinterpret_cast<void*>(Trigger)) &&
           Replace(table + 6, reinterpret_cast<void*>(gWait), reinterpret_cast<void*>(Wait));
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gFastWake{"fast_wake", Install, false, Changed};
