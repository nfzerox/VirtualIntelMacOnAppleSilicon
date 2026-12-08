// Native host-only synchronization fixture; no guest, VM or target injection.
import Foundation

enum EngineError: Error { case stop(String) }
private final class Counter: @unchecked Sendable {
    let lock: TranslationLock
    var value = 0
    var waits: UInt64 = 0
    var waitTicks: UInt64 = 0
    init() throws { lock = try TranslationLock() }
}

private func ticks(microseconds: UInt64) -> UInt64 {
    var timebase = mach_timebase_info_data_t()
    mach_timebase_info(&timebase)
    return microseconds * 1000 * UInt64(timebase.denom) / UInt64(timebase.numer)
}

private func busy(for duration: UInt64) {
    let end = mach_absolute_time() &+ duration
    while mach_absolute_time() < end {}
}

// From public PR #59: 4 workers taking 2 µs holds. Sleeping on every
// contended lock() measured ~25 µs per wait here; the bounded spin ~1.6 µs.
private func meanContendedWaitMicroseconds() throws -> Double {
    let counter = try Counter()
    let hold = ticks(microseconds: 2)
    let between = ticks(microseconds: 40)
    let group = DispatchGroup()
    for _ in 0..<4 {
        group.enter()
        DispatchQueue.global().async {
            for _ in 0..<10000 {
                busy(for: UInt64.random(in: 0...between))
                if !counter.lock.tryLock() {
                    let start = mach_absolute_time()
                    counter.lock.lock()
                    counter.waits += 1
                    counter.waitTicks += mach_absolute_time() - start
                }
                busy(for: hold)
                counter.lock.unlock()
            }
            group.leave()
        }
    }
    precondition(group.wait(timeout: .now() + 20) == .success)
    precondition(counter.waits > 0)
    return Double(counter.waitTicks) / Double(counter.waits) / Double(ticks(microseconds: 1))
}

@main struct TranslationLockTest {
    static func main() throws {
        let counter = try Counter()
        precondition(counter.lock.tryLock())
        precondition(!counter.lock.tryLock())
        counter.lock.unlock()
        let group = DispatchGroup()
        for _ in 0..<8 {
            group.enter()
            DispatchQueue.global().async {
                for _ in 0..<5000 {
                    counter.lock.lock()
                    counter.value += 1
                    counter.lock.unlock()
                }
                group.leave()
            }
        }
        precondition(group.wait(timeout: .now() + 20) == .success)
        precondition(counter.value == 40000)

        // Verify interruptible lockUnless gives up while held and wakes promptly on unlock.
        counter.lock.lock()
        var checks = 0
        let gaveUp = !counter.lock.lockUnless(timeoutNanos: 50_000) {
            checks += 1
            return checks >= 2
        }
        precondition(gaveUp && checks == 2)

        let woken = DispatchSemaphore(value: 0)
        DispatchQueue.global().async {
            let acquired = counter.lock.lockUnless(timeoutNanos: 500_000_000) { false }
            precondition(acquired)
            counter.value += 1
            counter.lock.unlock()
            woken.signal()
        }
        usleep(5_000)
        counter.lock.unlock()
        precondition(woken.wait(timeout: .now() + 2) == .success)
        precondition(counter.value == 40001)

        // Mixed contention stress: concurrent lock(), tryLock(), and lockUnless().
        let mixed = DispatchGroup()
        for worker in 0..<8 {
            mixed.enter()
            DispatchQueue.global().async {
                for i in 0..<4000 {
                    if (worker + i) % 3 == 0 {
                        while !counter.lock.lockUnless(timeoutNanos: 50_000, shouldGiveUp: { false }) {}
                    } else if (worker + i) % 3 == 1 {
                        if !counter.lock.tryLock() { counter.lock.lock() }
                    } else {
                        counter.lock.lock()
                    }
                    counter.value += 1
                    counter.lock.unlock()
                }
                mixed.leave()
            }
        }
        precondition(mixed.wait(timeout: .now() + 20) == .success)
        precondition(counter.value == 72001)

        let wait = try meanContendedWaitMicroseconds()
        guard wait < 8 else {
            print(String(format: "FAIL translator mutex: %.1f µs per contended wait for 2 µs holds", wait))
            exit(1)
        }
        print(String(format: "PASS translator mutex: atomic fast-path, try-lock, lockUnless, mixed 8-worker stress (72001 updates), %.1f µs per contended wait for 2 µs holds", wait))
    }
}
