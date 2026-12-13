// Copyright (c) 2026 Nicolae Popescu. MIT License.

/**
 * @brief A thread pool many owners share, built out of untangle::async::execution objects.
 *
 * N workers in continuous mode behind a shared queue. Nothing overtakes what is already queued.
 */
#ifndef UNTANGLE_EXECUTOR_SHARED_EXECUTOR_HPP
#define UNTANGLE_EXECUTOR_SHARED_EXECUTOR_HPP

#include <algorithm>
#include <async.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <print>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace untangle {

//! Numbers the shared pools that are not given a name, so no two are alike. Not unnamed_pools,
//! which owned_executor.hpp defines.
inline std::atomic<std::size_t> unnamed_shared_pools = {0};

/**
 * @brief Which workers may run a task: a pool has light workers, and may have heavy ones too.
 *
 * Heavy work goes to heavy workers, so a few long tasks cannot hold every worker while short ones
 * wait behind them.
 */
enum class task_type : std::uint8_t { light, heavy };

/**
 * @brief Runs tasks on a fixed pool of untangle::async::execution workers.
 *
 * \ref add_task() is the one door: it carries a callback and reports the result to it.
 *
 * Each worker keeps its own queue. A task goes to a worker when it is submitted - the first idle
 * one, else the one given the fewest since it last drained - and waits there for that worker.
 *
 * Workers are light or heavy (\ref task_type). A typed task goes to a worker of its type; an
 * untyped one to any worker.
 *
 * An owner that needs its tasks one at a time and in order takes a \ref next_queue_id() and adds
 * them to that ordered queue. Different queues run in parallel.
 *
 * @tparam actionT - The callable the pool runs. One pool runs one signature, arguments and result.
 */
template <typename actionT>
class shared_executor {
 public:
  /**
   * @brief Builds \p worker_count light workers, and no heavy one. They do not run until
   * \ref start().
   *
   * @param worker_count - How many workers to run. Must not be zero.
   * @param name - What its workers are named after, `<name>_light_<i>`, in every warning they
   * print. Left empty, it is `shared_pool_<n>`, numbered across the process, so two pools are never
   * alike.
   * @throws std::invalid_argument - \p worker_count is zero: such a pool could never run its work.
   */
  explicit shared_executor(std::size_t worker_count, std::string name = {})
      : shared_executor(worker_count, 0, std::move(name)) {}

  /**
   * @brief Builds \p light_count light workers and \p heavy_count heavy ones. They do not run
   * until \ref start().
   *
   * @param light_count - How many light workers to run. Must not be zero: an untyped or light task
   * could never run.
   * @param heavy_count - How many heavy workers to run. May be zero: heavy tasks then run on the
   * light workers, and the pool warns once.
   * @param name - What its workers are named after, `<name>_light_<i>` and `<name>_heavy_<i>`, in
   * every warning they print. Left empty, it is `shared_pool_<n>`, numbered across the process.
   * @throws std::invalid_argument - \p light_count is zero.
   */
  shared_executor(std::size_t light_count, std::size_t heavy_count, std::string name = {})
      : light_count_(light_count) {
    if (light_count == 0) {
      throw std::invalid_argument("executor: light_count must not be zero");
    }

    if (name.empty()) {
      name = "shared_pool_" + std::to_string(unnamed_shared_pools.fetch_add(1) + 1);
    }

    name_ = name;
    const std::size_t worker_count = light_count + heavy_count;
    workers_.reserve(worker_count);
    given_ = std::make_unique<std::atomic<std::size_t>[]>(worker_count);

    // The light workers first, then the heavy ones: each type is one contiguous range.
    for (std::size_t index = 0; index < worker_count; ++index) {
      auto next = worker_execution::create_instance(
          index < light_count ? name + "_light_" + std::to_string(index)
                              : name + "_heavy_" + std::to_string(index - light_count));

      // Tells the pool this worker has run everything it was given.
      next->on_finished = [this, index] { worker_drained(index); };

      // Carries what a task throws to the caller. Assigned here because a worker thread reads it.
      next->on_error = [this, worker = next->name](std::exception_ptr thrown) {
        report_task_error(worker, thrown);
      };

      // Adds the worker to the poll the destructor waits on.
      poll_.add(*next);

      workers_.push_back(std::move(next));
    }
  }

  //! Not copied or moved: every worker's callbacks hold this pool's `this`.
  shared_executor(const shared_executor&) = delete;
  shared_executor& operator=(const shared_executor&) = delete;
  shared_executor(shared_executor&&) = delete;
  shared_executor& operator=(shared_executor&&) = delete;

  /**
   * @brief Drains what was added, then stops the workers and destroys them.
   *
   * The drain is \ref wait(); the shutdown after it stops the workers, waits for each to leave its
   * thread, and destroys them only then. Both waits are unbounded and report on stderr meanwhile.
   *
   * @remark Nothing is dropped: a worker runs what it was given before it leaves its thread, a pool
   * stopped earlier included. Only what an ordered queue held when \ref stop() was called is lost.
   *
   * @attention This waits for the pool, not for what its work touched: see \ref wait().
   */
  ~shared_executor() {
    // Nothing is stopped before this, or the queue could never empty. wait() leaves the pool
    // accepting, so stop() follows at once: that window is the only one a shutdown would take.
    wait();
    stop();

    // Waits for every worker to leave its thread, which is what makes destroying them safe. A
    // different question from the wait above: a worker can be idle and still be in its thread.
    // A worker leaves within microseconds of stop(), so the first tick is short and doubles up to
    // the ceiling: a fixed tick made every destruction sleep it once.
    auto interval = std::chrono::milliseconds(report_first_ms);
    auto waited = std::chrono::microseconds(0);
    auto tick = std::chrono::microseconds(poll_first_us);

    while (poll_.is_running()) {  // time of check
      std::this_thread::sleep_for(tick);
      waited += tick;
      tick = std::min(tick * 2, std::chrono::microseconds(poll_max_ms * 1000));

      if (waited >= interval) {
        std::println(stderr, "executor: still waiting to stop after {}s - {} not left its thread{}",
                     std::chrono::duration_cast<std::chrono::seconds>(waited).count(),
                     count_workers(&worker_execution::is_running),
                     name_workers(&worker_execution::is_running));

        interval = std::min(interval * 2, std::chrono::milliseconds(report_max_ms));
      }
    }

    // time of use: no worker thread is left to reach workers_.
    workers_.clear();
  }

  /**
   * @brief Drains everything added so far, then leaves the pool as it was found.
   *
   * Drained means no worker has anything queued or running, so every task accepted before this has
   * run, and so has the callback of one - a callback runs inside the worker's drain, not after it.
   *
   * A barrier, not a shutdown: the workers keep their threads and work added afterwards runs as
   * before. Reusable, and one at a time - a second caller drains once the first has returned.
   *
   * The wait is unbounded and reports on stderr while it lasts.
   *
   * @attention New work is refused meanwhile, then accepting is restored, so a task that re-adds
   * itself cannot keep the drain from ending. Only work accepted before it began counts.
   *
   * @remark A stopped pool is waited for too: its workers run what they were given before they
   * leave, so the wait ends.
   *
   * @attention It waits for the work, not for what the work touched. Held as a member,
   * ~shared_executor() runs once the owner's derived parts and later members are gone: call this
   * before that.
   */
  void wait() {
    // One drain at a time: two threads between the exchange below and the restore at the end would
    // read each other's cleared flag, and the last one out could leave the pool refusing work.
    std::lock_guard<std::mutex> drain(wait_mutex_);

    // Put back exactly as found below: a wait must not leave a stopped pool accepting.
    const bool was_running = running_.exchange(false);

    {
      std::unique_lock<std::mutex> lock(mutex_);

      // Counted under the lock, before the first check: a worker that drains after this sees it and
      // notifies, and one that drained before it is seen by that first check.
      ++waiting_;

      // Waits for every worker to go idle.
      auto interval = std::chrono::milliseconds(report_first_ms);
      auto waited = std::chrono::milliseconds(0);

      while (!finished_cv_.wait_for(lock, interval, [this] { return nothing_running(); })) {
        waited += interval;

        std::println(
            stderr, "executor: still waiting to drain after {}s - {} queued, {} in a task{}",
            waited.count() / 1000, total_pending(), count_workers(&worker_execution::is_busy),
            name_workers(&worker_execution::is_busy));

        interval = std::min(interval * 2, std::chrono::milliseconds(report_max_ms));
      }

      --waiting_;
    }

    running_ = was_running;
  }

  /**
   * @brief Gives work that must report to a worker, which queues it.
   *
   * The first idle worker takes it, the warmest one; otherwise the worker given the fewest since it
   * last drained, and the task waits behind that worker's queue - in the order it arrived there.
   * Once the task has run, its callback is invoked with the result, on the worker's thread.
   *
   * @attention The last argument is the callback, which the signature cannot say: it arrives in
   * \p args and untangle::bind_task() splits it off. A missing or unusable one is a static_assert,
   * and so is a task that cannot be called with the arguments before it.
   *
   * @attention A task that throws is not notified - what it threw goes to \ref on_task_error - and
   * a refused one does not notify either, so a caller waiting on the callback alone waits for ever.
   *
   * @attention An empty callback or action is refused here too, silently: the answer is the report.
   * Only a run time check can see it, and a task that can neither run nor notify is turned away
   * before any worker is asked.
   *
   * @tparam Args - The argument types to bind, of which the last is the callback.
   * @param task - The task to run, copied into the worker's queue.
   * @param args - What to bind, followed by the callback. Copied by the worker's queue, so a task
   * taking a reference gets the pool's copy.
   *
   * @return true - accepted, and the callback will be notified once it has run.
   * @return false - refused by a pool not started, stopped, draining or being destroyed, by a
   * stopped worker, or because the task could never do its job. It will not run or notify.
   */
  template <typename... Args>
  bool add_task(const actionT& task, Args&&... args) {
    // The call the pool will make, which is not quite the one written at the call site: what
    // reaches the task is the copies the worker binds, so that is the call that has to compile.
    // Without this the mismatch surfaces deep inside bind_task()'s std::apply.
    static_assert(invocable_with_bound<Args...>(),
                  "executor: the task cannot be called with the arguments given to add_task() "
                  "before its callback");

    if (!running_ || task_is_empty(task, args...)) {
      return false;
    }

    return give_to_worker(pick_worker(), task, std::forward<Args>(args)...);
  }

  /**
   * @brief Gives work that must report to a worker as the overload above does, moving the task into
   * the queue rather than copying it. A temporary and a lambda land here.
   *
   * @tparam Args - The argument types to bind, of which the last is the callback.
   * @param task - The task to run, moved into the worker's queue.
   * @param args - What to bind, followed by the callback, as for the overload above.
   * @return true - accepted, and the callback will be notified once it has run.
   * @return false - refused, for the same reasons as the overload above. It will not run or notify.
   */
  template <typename... Args>
  bool add_task(actionT&& task, Args&&... args) {
    static_assert(invocable_with_bound<Args...>(),
                  "executor: the task cannot be called with the arguments given to add_task() "
                  "before its callback");

    if (!running_ || task_is_empty(task, args...)) {
      return false;
    }

    return give_to_worker(pick_worker(), std::move(task), std::forward<Args>(args)...);
  }

  /**
   * @brief Gives work that must report to a worker of \p type, as the untyped door does to any
   * worker: the first idle one of that type, else the one of that type given the fewest.
   *
   * A heavy task on a pool built with no heavy workers runs on a light one, and the pool warns
   * once, the first time, that it should be built with heavy workers.
   *
   * @tparam Args - The argument types to bind, of which the last is the callback.
   * @param type - Which workers may run it.
   * @param task - The task to run, copied into the worker's queue.
   * @param args - What to bind, followed by the callback, as for the untyped door.
   * @return true - accepted, and the callback will be notified once it has run.
   * @return false - refused, as by the untyped door.
   */
  template <typename... Args>
  bool add_task(task_type type, const actionT& task, Args&&... args) {
    static_assert(invocable_with_bound<Args...>(),
                  "executor: the task cannot be called with the arguments given to add_task() "
                  "before its callback");

    if (!running_ || task_is_empty(task, args...)) {
      return false;
    }

    return give_to_worker(pick_worker(type), task, std::forward<Args>(args)...);
  }

  /**
   * @brief Gives work that must report to a worker of \p type as the overload above does, moving
   * the task into the queue rather than copying it. A temporary and a lambda land here.
   *
   * @tparam Args - The argument types to bind, of which the last is the callback.
   * @param type - Which workers may run it.
   * @param task - The task to run, moved into the worker's queue.
   * @param args - What to bind, followed by the callback, as for the untyped door.
   * @return true - accepted, and the callback will be notified once it has run.
   * @return false - refused, as by the untyped door.
   */
  template <typename... Args>
  bool add_task(task_type type, actionT&& task, Args&&... args) {
    static_assert(invocable_with_bound<Args...>(),
                  "executor: the task cannot be called with the arguments given to add_task() "
                  "before its callback");

    if (!running_ || task_is_empty(task, args...)) {
      return false;
    }

    return give_to_worker(pick_worker(type), std::move(task), std::forward<Args>(args)...);
  }

  /**
   * @brief Hands out a new ordered queue id. Nothing is allocated: a queue exists only while it has
   * tasks, so it needs no release.
   *
   * @return An id never returned before by this pool, and never 0.
   */
  std::size_t next_queue_id() { return next_queue_id_.fetch_add(1, std::memory_order_relaxed); }

  /**
   * @brief Adds work that must report to the ordered queue \p queue_id.
   *
   * Tasks of one queue never overlap, and run and notify in the order added, each on a worker of
   * its own type: the next starts once the previous one's callback has returned. Added means the
   * order these calls take the lock, so one thread's order is kept and two threads' are not ordered
   * between them.
   *
   * What a task or its callback throws goes to \ref on_task_error, and the queue moves on.
   *
   * @attention A long queue holds its worker until it empties or changes type, and tasks given to
   * that worker wait behind it.
   *
   * @tparam Args - The argument types to bind, of which the last is the callback.
   * @param queue_id - The queue, from \ref next_queue_id().
   * @param type - Which workers may run it.
   * @param task - The task to run, copied into the queue.
   * @param args - What to bind, followed by the callback, as for the untyped door.
   * @return true - accepted. It runs and notifies, unless \ref stop() drops it first, which warns.
   * @return false - refused, as by the untyped door.
   */
  template <typename... Args>
  bool add_task(std::size_t queue_id, task_type type, const actionT& task, Args&&... args) {
    static_assert(invocable_with_bound<Args...>(),
                  "executor: the task cannot be called with the arguments given to add_task() "
                  "before its callback");

    if (!running_ || task_is_empty(task, args...)) {
      return false;
    }

    return add_ordered(queue_id, type, untangle::bind_task(task, std::forward<Args>(args)...));
  }

  /**
   * @brief Adds work to the ordered queue \p queue_id as the overload above does, moving the task
   * into the queue rather than copying it. A temporary and a lambda land here.
   *
   * @tparam Args - The argument types to bind, of which the last is the callback.
   * @param queue_id - The queue, from \ref next_queue_id().
   * @param type - Which workers may run it.
   * @param task - The task to run, moved into the queue.
   * @param args - What to bind, followed by the callback, as for the untyped door.
   * @return true - accepted, as for the overload above.
   * @return false - refused, as by the untyped door.
   */
  template <typename... Args>
  bool add_task(std::size_t queue_id, task_type type, actionT&& task, Args&&... args) {
    static_assert(invocable_with_bound<Args...>(),
                  "executor: the task cannot be called with the arguments given to add_task() "
                  "before its callback");

    if (!running_ || task_is_empty(task, args...)) {
      return false;
    }

    return add_ordered(queue_id, type,
                       untangle::bind_task(std::move(task), std::forward<Args>(args)...));
  }

  /**
   * @brief How many tasks are waiting in the workers' queues and the ordered queues, not yet taken
   * to run.
   *
   * @remark Advisory: true the moment it is read.
   */
  std::size_t pending() const { return total_pending(); }

  /**
   * @brief Starts every worker, and starts the pool accepting work.
   *
   * A pool refuses work until this is called, and again after \ref stop() until it is called anew,
   * which revives the workers too. Harmless twice over. \ref wait() needs nothing from here.
   */
  void start() {
    // The workers first, so anything accepted after this is handed to one that is running.
    for (auto& one : workers_) {
      one->start();
    }

    stopped_ = false;
    running_ = true;
  }

  /**
   * @brief Stops every worker. What they are already running, they finish.
   *
   * What the workers were given they still run, then leave; anything added afterwards is refused, a
   * running task included. What an ordered queue still holds is dropped, with a warning naming how
   * many. \ref start() revives the workers; harmless twice over.
   *
   * @attention It does not wait for the workers to leave their threads - only the destructor does,
   * and that wait is what makes destroying the pool safe.
   */
  void stop() {
    // First, so that nothing is accepted for workers that are about to stop. A task already on a
    // worker still runs; one arriving from here is refused.
    running_ = false;
    stopped_ = true;

    // No lock: a worker draining after stop() runs on_finished, which may take mutex_.
    for (auto& one : workers_) {
      one->stop();
    }
  }

  /**
   * @brief Called with whatever the work threw. Assigned by the caller.
   *
   * The only report of failed work, since \ref add_task() answered long
   * before it ran. Left unset, the pool warns on stderr. Rethrow the exception_ptr to read it.
   *
   * @remark A task's failure arrives here, and so does its callback's - so this can fire for a task
   * that succeeded, when only the telling failed.
   *
   * @attention It runs on a worker's thread, several at once. Assign it before the first
   * \ref add_task(), and let nothing escape it or a callback.
   */
  std::function<void(std::exception_ptr)> on_task_error;

 private:
  /**
   * @brief Hands what a task threw to \ref on_task_error, or warns on stderr when none is set.
   *
   * @param worker - The name of the worker that ran the task.
   * @param thrown - What the task threw.
   */
  void report_task_error(const std::string& worker, std::exception_ptr thrown) {
    if (on_task_error) {
      on_task_error(thrown);
      return;
    }

    try {
      std::rethrow_exception(thrown);
    } catch (const std::exception& e) {
      std::println(stderr, "warning: executor task on '{}' threw: {}", worker, e.what());
    } catch (...) {
      std::println(stderr, "warning: executor task on '{}' threw an unknown type", worker);
    }
  }

  /**
   * @brief Can a task be called with the copies bound from every one of \p Args but the last?
   *
   * The last is the callback, which untangle::bind_task() checks itself, and the rest reach the
   * task as the pool's own lvalues - so that, not the caller's argument types, is what is asked.
   *
   * @remark With no arguments at all there is no callback either, and bind_task() says so; this
   * answers true rather than adding a second, misleading error to its.
   */
  template <typename... Args>
  static consteval bool invocable_with_bound() {
    if constexpr (sizeof...(Args) == 0) {
      return true;
    } else {
      return invocable_with<std::tuple<std::decay_t<Args>...>>(
          std::make_index_sequence<sizeof...(Args) - 1>{});
    }
  }

  //! The half of invocable_with_bound() that needs the indices of what is bound.
  template <typename tupleT, std::size_t... index>
  static consteval bool invocable_with(std::index_sequence<index...>) {
    return std::is_invocable_v<actionT, std::tuple_element_t<index, tupleT>&...>;
  }

  using worker_execution = untangle::async::execution<actionT>;

  /**
   * @brief Picks the worker for an untyped task, from every worker, light and heavy alike.
   *
   * @return The index in workers_ of the first idle worker, else of the one given the fewest tasks
   * since it last drained.
   */
  std::size_t pick_worker() const { return pick_worker(0, workers_.size()); }

  /**
   * @brief Picks the worker for a task of \p type, from the workers of that type only.
   *
   * A light task picks among the light workers, a heavy task among the heavy ones. A pool built
   * with no heavy workers has nowhere to send a heavy task, so it picks a light worker instead, and
   * warns on stderr - the first time only - that the pool should be built with heavy workers.
   *
   * @param type - The task's type, which decides the workers to pick from.
   * @return The index in workers_ of the first idle worker of that type, else of the one of that
   * type given the fewest tasks since it last drained.
   */
  std::size_t pick_worker(task_type type) {
    if (type == task_type::light) {
      return pick_worker(0, light_count_);
    }

    if (light_count_ < workers_.size()) {
      return pick_worker(light_count_, workers_.size());
    }

    if (!heavy_fallback_warned_.exchange(true, std::memory_order_relaxed)) {
      std::println(stderr,
                   "warning: executor {}: a heavy task found no heavy workers and ran on a light "
                   "one - build the pool with (light_count, heavy_count) to dedicate heavy workers",
                   name_);
    }
    return pick_worker(0, light_count_);
  }

  /**
   * @brief Picks a worker among those at indices [\p first, \p last) of workers_.
   *
   * Read without a lock, so two submitters may pick alike: the counts steer balance only.
   *
   * @param first - The index of the first worker to consider.
   * @param last - One past the index of the last worker to consider. Must be greater than \p first.
   * @return The index of the first idle worker in the range, the warmest; else of the one in the
   * range given the fewest tasks since it last drained.
   */
  std::size_t pick_worker(std::size_t first, std::size_t last) const {
    std::size_t best = first;
    std::size_t best_count = given_[first].load(std::memory_order_relaxed);

    for (std::size_t index = first; index < last; ++index) {
      const std::size_t count = given_[index].load(std::memory_order_relaxed);
      if (count == 0) {
        return index;
      }
      if (count < best_count) {
        best = index;
        best_count = count;
      }
    }

    return best;
  }

  /**
   * @brief Hands a task, with its arguments and callback, to worker @p index, and counts it.
   *
   * The worker binds it, as for any caller of execution::add_task(): the task and its arguments are
   * forwarded once, from add_task() through here.
   *
   * @tparam action_t - The task's type as passed: a reference for one the caller keeps.
   * @return true - the worker queued it. false - the worker is stopped and refused it.
   */
  template <typename action_t, typename... Args>
  bool give_to_worker(std::size_t index, action_t&& task, Args&&... args) {
    // No lock: the counts only steer pick_worker(), so a stale one costs balance, not correctness.
    given_[index].fetch_add(1, std::memory_order_relaxed);

    if (workers_[index]->add_task(std::forward<action_t>(task), std::forward<Args>(args)...)) {
      return true;
    }

    // Only a stopped worker refuses: add_task() turned an empty task away before. Not counted, or
    // an idle worker would look busy until it is next given work and drains.
    forget_given(index);
    return false;
  }

  //! A task waiting in an ordered queue, sealed with its arguments and callback.
  struct ordered_task {
    //! Which workers may run it.
    task_type type;
    //! The task, ready to run.
    untangle::task_t task;
  };

  using ordered_queue_map = std::unordered_map<std::size_t, std::deque<ordered_task>>;

  /**
   * @brief Pushes a sealed task onto its ordered queue. A new queue gets a drain of the task's
   * type.
   *
   * @param queue_id - The queue.
   * @param type - Which workers may run it.
   * @param task - The task, sealed by untangle::bind_task().
   * @return true - queued.
   * @return false - the worker refused a new queue's drain, and the queue is gone.
   */
  bool add_ordered(std::size_t queue_id, task_type type, untangle::task_t task) {
    // Before the lock, so a refused task's captures are destroyed after it is released.
    typename ordered_queue_map::node_type refused;
    std::lock_guard<std::mutex> lock(ordered_queues_mutex_);

    const auto [found, is_new] = ordered_queues_.try_emplace(queue_id);

    if (!is_new) {
      found->second.push_back({type, std::move(task)});
      queued_in_order_.fetch_add(1);
      return true;
    }

    // Counted before its drain, which pending() takes back from the workers' count.
    queued_in_order_.fetch_add(1);
    bool taken = false;
    try {
      found->second.push_back({type, std::move(task)});
      taken = add_drain(queue_id, type);
    } catch (...) {
      // A queue with no drain would look busy to wait() for ever.
      queued_in_order_.fetch_sub(1);
      refused = ordered_queues_.extract(found);
      throw;
    }

    if (!taken) {
      queued_in_order_.fetch_sub(1);
      refused = ordered_queues_.extract(found);
      return false;
    }

    return true;
  }

  /**
   * @brief Gives a worker of \p type a drain of the queue \p queue_id, and counts it. Called with
   * the queues' lock held.
   *
   * Does not check running_, so \ref wait() runs a queue to its end.
   *
   * @param queue_id - The queue to drain.
   * @param type - Which workers may run the drain, and which of the queue's tasks it runs.
   * @return true - the worker queued it.
   * @return false - the worker is stopped and refused it.
   */
  bool add_drain(std::size_t queue_id, task_type type) {
    const std::size_t index = pick_worker(type);
    given_[index].fetch_add(1, std::memory_order_relaxed);

    // Counted before the worker can start it, so the drain never takes back an uncounted one.
    drains_waiting_.fetch_add(1);
    bool queued = false;
    try {
      queued = workers_[index]->add_queued_task([this, queue_id, type, index] {
        drains_waiting_.fetch_sub(1);
        drain(queue_id, type, index);
        return true;
      });
    } catch (...) {
      drains_waiting_.fetch_sub(1);
      throw;
    }

    if (queued) {
      return true;
    }

    drains_waiting_.fetch_sub(1);
    forget_given(index);
    return false;
  }

  /**
   * @brief Runs the queue's tasks in turn, on the worker's thread, while they are of its type.
   *
   * An empty queue is erased, and a task of the other type gets a drain of that type. The queue
   * stays in the map until then, so \ref wait() sees it through a hand-over.
   *
   * @param queue_id - The queue to drain.
   * @param type - Which of the queue's tasks this drain runs.
   * @param index - The worker it runs on, named if a task throws.
   */
  void drain(std::size_t queue_id, task_type type, std::size_t index) {
    while (true) {
      // Destroyed after the lock is released: its captures are the caller's code.
      untangle::task_t task;
      {
        std::unique_lock<std::mutex> lock(ordered_queues_mutex_);
        const auto found = ordered_queues_.find(queue_id);
        auto& queue = found->second;

        if (stopped_) {
          drop_queue(lock, found);
          return;
        }

        if (queue.empty()) {
          ordered_queues_.erase(found);
          return;
        }

        if (queue.front().type != type) {
          hand_over(lock, found);
          return;
        }

        task = std::move(queue.front().task);
        queue.pop_front();
        queued_in_order_.fetch_sub(1);
      }

      run_ordered(task, index);
    }
  }

  /**
   * @brief Gives the queue's next task's type a drain. If no worker can take one, the queue would
   * be stuck, so it is dropped instead.
   *
   * @param lock - The queues' lock, held.
   * @param found - The queue.
   */
  void hand_over(std::unique_lock<std::mutex>& lock, typename ordered_queue_map::iterator found) {
    bool taken = false;
    try {
      taken = add_drain(found->first, found->second.front().type);
    } catch (const std::bad_alloc&) {
      // Falls through to the drop below.
    }

    if (!taken) {
      drop_queue(lock, found);
    }
  }

  /**
   * @brief Removes a queue and warns how many tasks it held. Releases the lock, as the tasks'
   * captures are the caller's code.
   *
   * @param lock - The queues' lock, held. Released on return.
   * @param found - The queue.
   */
  void drop_queue(std::unique_lock<std::mutex>& lock, typename ordered_queue_map::iterator found) {
    const std::size_t queue_id = found->first;
    const auto dropped = ordered_queues_.extract(found);
    const std::size_t count = dropped.mapped().size();
    queued_in_order_.fetch_sub(count);
    lock.unlock();

    if (count > 0) {
      std::println(stderr, "warning: executor {}: dropped {} tasks of ordered queue {}", name_,
                   count, queue_id);
    }
  }

  /**
   * @brief Runs one task of a queue. What it, its callback or the error handler throws stops here,
   * or the queue would never move on.
   *
   * @param task - The task to run.
   * @param index - The worker it runs on, named in the report.
   */
  void run_ordered(const untangle::task_t& task, std::size_t index) {
    try {
      task();
    } catch (...) {
      try {
        report_task_error(workers_[index]->name, std::current_exception());
      } catch (...) {
        std::println(stderr, "warning: executor {}: on_task_error threw", name_);
      }
    }
  }

  /**
   * @brief Whether untangle::bind_task() would build an empty task from these: the action or its
   * callback - the last argument - is empty, so it could never run or notify. Read by reference:
   * nothing is copied or moved.
   */
  template <typename... Args>
  static bool task_is_empty(const actionT& task, const Args&... args) {
    if constexpr (testable_for_emptiness<actionT>) {
      if (!task) {
        return true;
      }
    }

    if constexpr (sizeof...(Args) > 0) {
      const auto& callback = std::get<sizeof...(Args) - 1>(std::forward_as_tuple(args...));
      if constexpr (testable_for_emptiness<std::decay_t<decltype(callback)>>) {
        if (!callback) {
          return true;
        }
      }
    }

    return false;
  }

  /**
   * @brief Takes back the count of a task the worker refused, unless a drain has reset it since.
   */
  void forget_given(std::size_t index) {
    std::size_t count = given_[index].load(std::memory_order_relaxed);
    while (count > 0 &&
           !given_[index].compare_exchange_weak(count, count - 1, std::memory_order_relaxed)) {
    }
  }

  /**
   * @brief Called on the worker's own thread once it has run everything it was given.
   */
  void worker_drained(std::size_t index) {
    given_[index].store(0, std::memory_order_relaxed);

    // The lock only for a wait(), which counts itself under it before its first check.
    if (waiting_.load() > 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      finished_cv_.notify_all();
    }
  }

  /**
   * @brief What the workers and the ordered queues hold queued, summed. A drain waiting on a worker
   * is not a task: its queue's tasks are counted already.
   *
   * @return The waiting tasks. Never below zero: a waiting drain's queue holds a counted task.
   */
  std::size_t total_pending() const {
    std::size_t total = queued_in_order_.load();
    for (const auto& one : workers_) {
      total += one->pending();
    }
    return total - drains_waiting_.load();
  }

  /**
   * @brief Is every worker idle?
   *
   * Asked of the workers rather than tallied here, so it cannot drift from what they are doing.
   *
   * @remark The ordered queues first: the workers are read one by one, so a hand-over can slip
   * between two reads and leave every worker looking idle. A queue stays in the map through it.
   *
   * @return true - no ordered queue is left and every worker is idle.
   */
  bool nothing_running() const {
    {
      std::lock_guard<std::mutex> lock(ordered_queues_mutex_);
      if (!ordered_queues_.empty()) {
        return false;
      }
    }

    for (const auto& one : workers_) {
      if (one->is_busy()) {
        return false;
      }
    }

    return true;
  }

  /**
   * @brief How many workers \p state holds for. Call the is_busy() form with the mutex held.
   *
   * @param state - \ref worker_execution::is_busy or \ref worker_execution::is_running.
   */
  std::size_t count_workers(bool (worker_execution::*state)() const) const {
    std::size_t count = 0;

    for (const auto& one : workers_) {
      if ((one.get()->*state)()) {
        ++count;
      }
    }

    return count;
  }

  /**
   * @brief The names of those same workers, for a report that has to say which one.
   *
   * @return The matching names behind a ": " separator, or empty when none match, so either way
   * it appends to a message cleanly.
   */
  std::string name_workers(bool (worker_execution::*state)() const) const {
    std::string names;

    for (const auto& one : workers_) {
      if ((one.get()->*state)()) {
        names += names.empty() ? ": " : ", ";
        names += one->name;
      }
    }

    return names;
  }

  //! How long the destructor first sleeps before it asks again whether the workers have left, and
  //! the ceiling that sleep doubles to.
  static constexpr int poll_first_us = 100;
  static constexpr int poll_max_ms = 50;

  //! How long a wait may be silent before it reports, and the ceiling its interval doubles to.
  static constexpr int report_first_ms = 1000;
  static constexpr int report_max_ms = 30000;

  mutable std::mutex mutex_;
  std::condition_variable finished_cv_;

  //! Serialises wait(). Not mutex_, which finished_cv_ has to own while it waits.
  std::mutex wait_mutex_;

  //! Stands in for joining the workers, which are detached and cannot be joined. Holds this pool's
  //! workers and nothing else, so the destructor waits for those and no others.
  async::execution_poll poll_;

  std::vector<std::shared_ptr<worker_execution>> workers_;

  //! Per worker: tasks given since it last drained. Steers pick_worker() only, so read unlocked.
  std::unique_ptr<std::atomic<std::size_t>[]> given_;

  //! How many wait() calls are waiting. A drained worker takes mutex_ to notify only then.
  std::atomic<std::size_t> waiting_ = {0};
  //! Whether the pool accepts work. False until start(), false from stop(), and false for as long
  //! as wait() is draining, which puts back whatever it found.
  std::atomic_bool running_ = {false};

  //! How many of workers_, from the front, are light; the rest are heavy.
  std::size_t light_count_;

  //! What the workers are named after, for the pool's own warnings.
  std::string name_;

  //! Whether the pool has warned that a heavy task found no heavy worker. Once is enough.
  std::atomic_bool heavy_fallback_warned_ = {false};

  //! Guards ordered_queues_. Taken after mutex_, never before it.
  mutable std::mutex ordered_queues_mutex_;

  //! Each ordered queue's waiting tasks. A queue is here exactly while a drain of it is given out.
  ordered_queue_map ordered_queues_;

  //! The id the next \ref next_queue_id() returns. Starts at 1, so 0 is never one.
  std::atomic<std::size_t> next_queue_id_ = {1};

  //! How many tasks the ordered queues hold, for \ref pending().
  std::atomic<std::size_t> queued_in_order_ = {0};

  //! How many drains wait on a worker, not yet started: \ref pending() takes them back from the
  //! workers' count.
  std::atomic<std::size_t> drains_waiting_ = {0};

  //! Whether stop() was called since start(). Not running_, which wait() clears too and which must
  //! still drain.
  std::atomic_bool stopped_ = {false};
};

}  // namespace untangle

#endif  // UNTANGLE_EXECUTOR_SHARED_EXECUTOR_HPP
