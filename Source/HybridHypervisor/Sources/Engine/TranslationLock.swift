import Foundation

/// All vCPUs publish into one code cache. Uncontended lock/tryLock/unlock use a
/// single userspace atomic word (zero mutex/syscall overhead). A translation
/// holds the lock for a few microseconds, less than it takes to wake a waiter
/// that sleeps, so a contended `lock()` spins briefly first; after that it
/// blocks on a condition variable rather than keep burning a host core while
/// the owner has been descheduled.
final class TranslationLock: @unchecked Sendable {
    // Bit 0 = held (1); bits 1..30 = count of sleeping/entering waiters (step 2).
    private let state: UnsafeMutablePointer<Int32>
    private let mutex: UnsafeMutablePointer<pthread_mutex_t>
    private let cond: UnsafeMutablePointer<pthread_cond_t>

    init() throws {
        state = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
        state.initialize(to: 0)
        do {
            mutex = try Self.makeMutex()
        } catch {
            state.deinitialize(count: 1)
            state.deallocate()
            throw error
        }
        do {
            cond = try Self.makeCond()
        } catch {
            pthread_mutex_destroy(mutex)
            mutex.deinitialize(count: 1)
            mutex.deallocate()
            state.deinitialize(count: 1)
            state.deallocate()
            throw error
        }
    }

    private static func makeMutex() throws -> UnsafeMutablePointer<pthread_mutex_t> {
        var attributes = pthread_mutexattr_t()
        var status = pthread_mutexattr_init(&attributes)
        guard status == 0 else { throw EngineError.stop("translator mutex attributes: \(status)") }
        defer { pthread_mutexattr_destroy(&attributes) }
        // First-fit avoids reserving every short critical section for a
        // sleeping waiter. A launch can make all vCPUs request translations;
        // strict FIFO hand-off then pays a scheduler round trip at each one.
        // Mutual exclusion and the cache-reset gate are unchanged.
        status = pthread_mutexattr_setpolicy_np(&attributes, PTHREAD_MUTEX_POLICY_FIRSTFIT_NP)
        guard status == 0 else { throw EngineError.stop("translator mutex policy: \(status)") }
        let result = UnsafeMutablePointer<pthread_mutex_t>.allocate(capacity: 1)
        result.initialize(to: pthread_mutex_t())
        status = pthread_mutex_init(result, &attributes)
        guard status == 0 else {
            result.deinitialize(count: 1)
            result.deallocate()
            throw EngineError.stop("translator mutex: \(status)")
        }
        return result
    }

    private static func makeCond() throws -> UnsafeMutablePointer<pthread_cond_t> {
        let result = UnsafeMutablePointer<pthread_cond_t>.allocate(capacity: 1)
        result.initialize(to: pthread_cond_t())
        let status = pthread_cond_init(result, nil)
        guard status == 0 else {
            result.deinitialize(count: 1)
            result.deallocate()
            throw EngineError.stop("translator cond: \(status)")
        }
        return result
    }

    @inline(__always) private func tryAcquireBit() -> Bool {
        if OSAtomicCompareAndSwap32Barrier(0, 1, state) { return true }
        while true {
            let cur = OSAtomicAdd32Barrier(0, state)
            if (cur & 1) != 0 { return false }
            if OSAtomicCompareAndSwap32Barrier(cur, cur | 1, state) { return true }
        }
    }

    @inline(__always) func tryLock() -> Bool {
        tryAcquireBit()
    }

    @inline(__always) func lock() {
        if OSAtomicCompareAndSwap32Barrier(0, 1, state) { return }
        lockSlow()
    }

    private func lockSlow() {
        let deadline = mach_absolute_time() &+ Self.spinTicks
        repeat {
            if tryAcquireBit() { return }
        } while mach_absolute_time() < deadline
        pthread_mutex_lock(mutex)
        OSAtomicAdd32Barrier(2, state)
        while !tryAcquireBit() {
            pthread_cond_wait(cond, mutex)
        }
        OSAtomicAdd32Barrier(-2, state)
        pthread_mutex_unlock(mutex)
    }

    // 10 µs (from public PR #59's measurements): most contended waits end
    // sooner, and waking a waiter that sleeps costs 10 to 20 µs.
    private static let spinTicks: UInt64 = {
        var timebase = mach_timebase_info_data_t()
        mach_timebase_info(&timebase)
        return 10_000 * UInt64(timebase.denom) / UInt64(timebase.numer)
    }()

    /// Waits for the lock until it is released or `shouldGiveUp()` returns true
    /// on a periodic wakeup, avoiding tight `sched_yield()` spin storms while
    /// still waking immediately on `unlock()`. Spins briefly first just like
    /// `lockSlow()` because translations typically hold the lock for only a few
    /// microseconds, far shorter than a kernel condvar sleep/wake round trip.
    func lockUnless(timeoutNanos: Int = 100_000, shouldGiveUp: () -> Bool) -> Bool {
        if tryAcquireBit() { return true }
        let deadline = mach_absolute_time() &+ Self.spinTicks
        repeat {
            if shouldGiveUp() { return false }
            if tryAcquireBit() { return true }
        } while mach_absolute_time() < deadline
        pthread_mutex_lock(mutex)
        OSAtomicAdd32Barrier(2, state)
        while !tryAcquireBit() {
            if shouldGiveUp() {
                OSAtomicAdd32Barrier(-2, state)
                pthread_mutex_unlock(mutex)
                return false
            }
            var ts = timespec(tv_sec: timeoutNanos / 1_000_000_000, tv_nsec: timeoutNanos % 1_000_000_000)
            pthread_cond_timedwait_relative_np(cond, mutex, &ts)
        }
        OSAtomicAdd32Barrier(-2, state)
        pthread_mutex_unlock(mutex)
        return true
    }

    @inline(__always) func unlock() {
        // Fast path: held with zero waiters (state == 1 -> 0).
        if OSAtomicCompareAndSwap32Barrier(1, 0, state) { return }
        unlockSlow()
    }

    private func unlockSlow() {
        pthread_mutex_lock(mutex)
        let prev = OSAtomicAnd32OrigBarrier(UInt32(bitPattern: ~Int32(1)), UnsafeMutableRawPointer(state).assumingMemoryBound(to: UInt32.self))
        let wake = (prev & ~Int32(1)) != 0
        pthread_mutex_unlock(mutex)
        if wake {
            pthread_cond_signal(cond)
        }
    }

    deinit {
        pthread_cond_destroy(cond)
        cond.deinitialize(count: 1)
        cond.deallocate()
        pthread_mutex_destroy(mutex)
        mutex.deinitialize(count: 1)
        mutex.deallocate()
        state.deinitialize(count: 1)
        state.deallocate()
    }
}
