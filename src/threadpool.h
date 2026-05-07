#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>
#include <vector>

class ThreadPool {
 public:
  using Task = std::function<void()>;

  // starts fixed number of worker threads
  explicit ThreadPool(size_t thread_count) : stopping_(false) {
    StartWorkers(thread_count);
  }

  // stops the pool and joins all worker threads
  ~ThreadPool() {
    Stop();
    JoinWorkers();
  }

  // queues a task for execution by a worker thread
  void Submit(Task task) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tasks_.push(std::move(task));
    }
    cv_.notify_one();
  }

 private:
  // creates all worker threads for the pool
  void StartWorkers(size_t thread_count) {
    for (size_t i = 0; i < thread_count; ++i) {
      workers_.emplace_back([this]() { WorkerLoop(); });
    }
  }

  // repeatedly pulls and runs tasks until shutdown
  void WorkerLoop() {
    while (true) {
      Task task = TakeTask();
      if (!task) {
        return;
      }
      task();
    }
  }

  // waits for work and returns the next available task
  Task TakeTask() {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this]() { return stopping_ || !tasks_.empty(); });
    if (tasks_.empty()) {
      return Task();
    }
    Task task = std::move(tasks_.front());
    tasks_.pop();
    return task;
  }

  // marks the pool as stopping and wakes all workers
  void Stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
    }
    cv_.notify_all();
  }

  // joins every worker thread owned by the pool
  void JoinWorkers() {
    for (auto& worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }

  std::vector<std::thread> workers_;
  std::queue<Task> tasks_;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool stopping_;
};
