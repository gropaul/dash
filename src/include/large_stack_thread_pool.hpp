#pragma once

#include "duckdb/common/exception.hpp"

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <vector>

#ifndef _WIN32
#include <pthread.h>
#endif

namespace duckdb {

// httplib's ThreadPool with 8 MB stacks. It uses std::thread, whose stack (512 KB on macOS, 1 MB on Windows) overflows
// when DuckDB plans a deep query.
class LargeStackThreadPool final : public duckdb_httplib_openssl::TaskQueue {
public:
	static constexpr size_t STACK_SIZE = 8 * 1024 * 1024;

	explicit LargeStackThreadPool(size_t thread_count) : threads(thread_count) {
		for (auto &thread : threads) {
			if (!Start(thread)) {
				throw IOException("Could not start an HTTP worker thread");
			}
		}
	}

	bool enqueue(std::function<void()> job) override {
		{
			std::lock_guard<std::mutex> lock(mutex);
			jobs.push(std::move(job));
		}
		wake_up.notify_one();
		return true;
	}

	void shutdown() override {
		{
			std::lock_guard<std::mutex> lock(mutex);
			shutting_down = true;
		}
		wake_up.notify_all();
		for (auto &thread : threads) {
			Join(thread);
		}
	}

private:
	void Work() {
		std::unique_lock<std::mutex> lock(mutex);
		while (true) {
			wake_up.wait(lock, [this] { return shutting_down || !jobs.empty(); });
			if (jobs.empty()) {
				return;
			}
			auto job = std::move(jobs.front());
			jobs.pop();
			lock.unlock();
			job();
			lock.lock();
		}
	}

#ifdef _WIN32
	using thread_t = HANDLE;

	static DWORD WINAPI Run(LPVOID pool) {
		static_cast<LargeStackThreadPool *>(pool)->Work();
		return 0;
	}

	bool Start(thread_t &thread) {
		thread = CreateThread(nullptr, STACK_SIZE, Run, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
		return thread != nullptr;
	}

	static void Join(thread_t thread) {
		WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);
	}
#else
	using thread_t = pthread_t;

	static void *Run(void *pool) {
		static_cast<LargeStackThreadPool *>(pool)->Work();
		return nullptr;
	}

	bool Start(thread_t &thread) {
		pthread_attr_t attributes;
		pthread_attr_init(&attributes);
		pthread_attr_setstacksize(&attributes, STACK_SIZE);
		auto error = pthread_create(&thread, &attributes, Run, this);
		pthread_attr_destroy(&attributes);
		return error == 0;
	}

	static void Join(thread_t thread) {
		pthread_join(thread, nullptr);
	}
#endif

	std::vector<thread_t> threads;
	std::queue<std::function<void()>> jobs;
	bool shutting_down = false;
	std::mutex mutex;
	std::condition_variable wake_up;
};

} // namespace duckdb
