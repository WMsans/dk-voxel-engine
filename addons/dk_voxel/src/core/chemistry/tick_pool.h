// Small worker pool for parallelising per-fragment chemistry steps within SimSet::tick. Godot-free.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace dkv::chem {

int default_helpers();

class TickPool {
public:
	explicit TickPool(int helpers);
	~TickPool();

	TickPool(const TickPool &) = delete;
	TickPool &operator=(const TickPool &) = delete;

	void run(int n, const std::function<void(int)> &f);
	int helpers() const { return (int)threads_.size(); }

private:
	void worker();

	std::vector<std::thread> threads_;
	std::mutex mtx_;
	std::condition_variable cv_work_;
	std::condition_variable cv_done_;
	const std::function<void(int)> *fn_ = nullptr;
	std::atomic<int> next_{0};
	int total_ = 0;
	int active_ = 0;
	uint64_t batch_ = 0;
	bool stop_ = false;
};

} // namespace dkv::chem
