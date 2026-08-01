#pragma once
// =============================================================================
// Stage 2: the mutex logger.
//
// GOAL: get file I/O off the hot path. The calling ("producer") thread formats
// a message and hands it to a background ("consumer") thread through a shared
// queue. The producer never touches the disk, so the ~657us worst-case flush
// stall we saw from fprintf/spdlog moves off the caller and onto a thread that
// nobody is waiting for. Formatting still happens on the hot path for now —
// stage 3 attacks the lock, stage 4 attacks the formatting.
//
// This is the classic producer/consumer pattern. If you've used a
// BlockingQueue + a worker thread in Java, you already know the shape; the C++
// pieces just have different names. This file maps them for you.
//
// -----------------------------------------------------------------------------
// C++ CONCEPTS IN THIS FILE (vs. what you know from Java)
// -----------------------------------------------------------------------------
//
// #pragma once
//     Header files have no equivalent in Java. A .hpp is textually pasted into
//     every .cpp that #includes it. "#pragma once" tells the compiler to paste
//     it at most once per translation unit, preventing duplicate-definition
//     errors. Think of it as an include guard.
//
// RAII + DESTRUCTORS  (this is THE big idea)
//     In Java you'd call logger.close() in a finally block and hope nobody
//     forgets. In C++ an object's destructor (~Logger) runs *automatically and
//     deterministically* the moment the object goes out of scope. We exploit
//     this: the destructor is where we flush the queue and shut the background
//     thread down cleanly. "Resource Acquisition Is Initialization" = tie a
//     resource's lifetime to an object's lifetime. The whole language leans on
//     this; get comfortable with it.
//
// std::mutex + std::unique_lock / std::lock_guard
//     Java's `synchronized(obj) { ... }` becomes: construct a lock_guard/
//     unique_lock on a std::mutex; it locks in its constructor and unlocks in
//     its destructor (RAII again — you never manually unlock). lock_guard is
//     the simple one. unique_lock is the flexible one you can hand to a
//     condition_variable and unlock/relock manually — the consumer needs that.
//
// std::condition_variable
//     Java's Object.wait()/notify()/notifyAll(). cv_.wait(lock, predicate)
//     atomically releases the mutex and sleeps until notified AND the predicate
//     is true. The predicate matters: condition variables can wake "spuriously"
//     (with no notify at all), so you must re-check the condition on wake —
//     the predicate overload does that loop for you. notify_one() wakes one
//     waiter; notify_all() wakes all.
//
// std::thread
//     Like a Java Thread, but it does NOT stop when the object dies — you must
//     join() it (wait for it to finish) before the std::thread is destroyed, or
//     the program calls std::terminate(). The destructor is where we join.
//
// MOVE SEMANTICS ( std::move )
//     Java copies references cheaply. In C++ a std::string owns its heap
//     buffer, so copying one copies bytes. std::move(x) says "I'm done with x,
//     steal its guts instead of copying" — it transfers the buffer with no
//     allocation. We move strings into and out of the queue to avoid needless
//     copies. After you std::move(x), treat x as empty.
//
// = delete
//     A Logger owns a thread and a file — copying one makes no sense. Deleting
//     the copy constructor/assignment makes the compiler reject any accidental
//     copy. (A logger is a unique resource, like a Java object you'd never
//     clone.)
// =============================================================================

#include <condition_variable>
#include <fstream>
#include <mutex>
#include <queue>
#include <string>
#include <thread>

namespace fastlog {

class Logger {
public:
    // -------------------------------------------------------------------------
    // Constructor: open the file, then start the background thread.
    //
    // TODO(you):
    //   1. Open `file_` on `path`. std::ofstream can be opened via its
    //      constructor or file_.open(path). (Members are initialized in the
    //      order they're declared below; you can open in the constructor body.)
    //   2. Launch the worker: `worker_ = std::thread(&Logger::background_loop,
    //      this);`  — this starts background_loop() running on a new thread.
    //      Passing `this` is how a member function gets its object (Java does
    //      this implicitly; C++ makes it explicit).
    //
    // Why open the file before starting the thread? The thread will immediately
    // try to write to it. Ordering matters.
    // -------------------------------------------------------------------------
    explicit Logger(const std::string& path) {
        file_.open(path);
        worker_ = std::thread(&Logger::background_loop, this);
    }

    // -------------------------------------------------------------------------
    // Destructor: signal shutdown, wake the worker, wait for it to drain+exit.
    //
    // This runs automatically when the Logger is destroyed (e.g. mlog.reset()
    // in the benchmark's teardown). It must guarantee every queued message is
    // written before returning — that's your flush.
    //
    // TODO(you):
    //   1. Lock the mutex, set `stop_ = true`, unlock. (Scope a lock_guard in
    //      a { } block, or unlock before the next step — you must NOT hold the
    //      lock when you notify, and you must NOT hold it when you join.)
    //   2. cv_.notify_one();  — wake the worker so it sees stop_ and finishes.
    //   3. if (worker_.joinable()) worker_.join();  — block until the worker
    //      thread has fully drained the queue and returned.
    //
    // Think about: why set the flag *under the lock* rather than just writing
    // stop_ = true? (Hint: the worker reads stop_ under the same lock. Sharing
    // a plain bool across threads without synchronization is a data race —
    // undefined behavior in C++, even for a bool.)
    // -------------------------------------------------------------------------
    ~Logger() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }

        cv_.notify_one();

        if (worker_.joinable()) {
            worker_.join();
        }
    }

    // A Logger is a unique resource — forbid copying. (Already done for you;
    // this is the idiom. Leave it.)
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // -------------------------------------------------------------------------
    // log(): THE HOT PATH. Called by the producer thread on every log call.
    // Keep it short — everything here is latency the caller pays for.
    //
    // We take the message BY VALUE (std::string, not const std::string&) on
    // purpose: the caller builds a temporary string and we want to *move* it
    // into the queue with zero extra copies. Taking by value lets the caller's
    // temporary be moved into `msg`, and then you move `msg` into the queue.
    //
    // TODO(you):
    //   1. Lock the mutex (a std::lock_guard<std::mutex> over the next steps).
    //   2. queue_.push(std::move(msg));  — hand the string to the queue,
    //      stealing its buffer instead of copying.
    //   3. Release the lock BEFORE notifying (let the lock_guard go out of
    //      scope, or use a nested { } block), then cv_.notify_one() to wake the
    //      worker. Notifying while still holding the lock isn't wrong, but it
    //      can make the woken worker immediately block on the lock you still
    //      hold — a small, classic inefficiency worth knowing.
    //
    // Design question to sit with: this still formats the string on the caller
    // (in the benchmark, via snprintf) AND takes a lock AND may allocate for
    // the queue node. Which of those three do you think dominates the latency?
    // Stage 3 (lock-free ring) and stage 4 (no formatting, no alloc) will let
    // you answer with measurements.
    // -------------------------------------------------------------------------
    void log(std::string msg) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push(std::move(msg));
        }

        cv_.notify_one();
    }

private:
    // -------------------------------------------------------------------------
    // background_loop(): runs on the worker thread. Consume + write until told
    // to stop AND the queue is empty.
    //
    // The key performance idea here is BATCH DRAINING: don't hold the lock
    // while writing to disk, and don't wake/lock once per message. Instead:
    //   - lock, wait until (queue not empty OR stop_),
    //   - swap the ENTIRE queue into a local empty queue, then UNLOCK,
    //   - write the local batch to the file with the lock released.
    // While you're writing the batch (slow, no lock held), producers can keep
    // enqueuing freely. Swapping is O(1) — std::queue has a .swap() / you can
    // std::swap(local, queue_). This is the difference between the lock being
    // held for nanoseconds vs. for the whole disk write.
    //
    // TODO(you), rough shape:
    //   while (true) {
    //     std::queue<std::string> batch;
    //     {
    //       std::unique_lock<std::mutex> lock(mutex_);
    //       cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
    //       // woke up because there's work or we're shutting down
    //       std::swap(batch, queue_);         // grab everything, O(1)
    //       bool done = stop_ && queue_.empty();
    //       // (lock released here as `lock` goes out of scope at the } below)
    //       ...
    //     }
    //     // write `batch` to file_ here, WITHOUT the lock held
    //     while (!batch.empty()) { file_ << batch.front() << '\n'; batch.pop(); }
    //     if (done) break;   // stop_ was set and nothing left — exit the thread
    //   }
    //   file_.flush();   // make sure the OS has it before we return
    //
    // The lambda `[this]{ ... }` captures the Logger so the predicate can read
    // stop_/queue_. Lambdas are C++'s anonymous functions — closest Java analog
    // is a lambda/anonymous class capturing `this`.
    //
    // Careful with `done`: you must decide to exit based on state read UNDER the
    // lock, but perform the final write and the break OUTSIDE it. Structure the
    // scopes so `done` is computed while locked and used after unlocking.
    // -------------------------------------------------------------------------
    void background_loop() {
        while(true) {
            std::queue<std::string> batch;
            bool done = false;

            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] {return stop_ || !queue_.empty();});
                std::swap(batch, queue_);
                done = stop_;
            }

            while(!batch.empty()) {
                file_ << batch.front() << '\n';
                batch.pop();
            }

            if (done) {
                break;
            }
        }

        file_.flush();
    }

    // ---- shared state ----
    // file_ is touched ONLY by the worker thread, so it needs no lock.
    // queue_ and stop_ are shared between producer and worker: every access to
    // them must happen under mutex_.
    std::ofstream           file_;
    std::mutex              mutex_;
    std::condition_variable cv_;
    std::queue<std::string> queue_;   // guarded by mutex_
    bool                    stop_ = false;   // guarded by mutex_
    std::thread             worker_;   // declared LAST so it's constructed last
                                       // and destroyed first — see note below.
    // Member init/destroy order = declaration order. worker_ is last, so at
    // destruction it's torn down first; but we join it manually in ~Logger
    // before any of the state it uses (file_, queue_) is destroyed. Ordering
    // like this is a real source of C++ bugs — worth internalizing early.
};

}  // namespace fastlog
