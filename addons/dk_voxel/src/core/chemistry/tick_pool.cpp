#include "core/chemistry/tick_pool.h"

#include <algorithm>

namespace dkv::chem {

int default_helpers() {
	const unsigned cores = std::thread::hardware_concurrency();
	if (cores <= 2) return 0;
	return std::min(3, (int)(cores / 2));
}

TickPool::TickPool(int helpers) {
	const int n = std::max(0, helpers);
	threads_.reserve(n);
	for (int i = 0; i < n; i++) threads_.emplace_back([this] { worker(); });
}

TickPool::~TickPool() {
	if (threads_.empty()) return;
	{
		std::lock_guard lk(mtx_);
		stop_ = true;
	}
	cv_work_.notify_all();
	for (std::thread &t : threads_)
		if (t.joinable()) t.join();
}

void TickPool::worker() {
	uint64_t seen = 0;
	for (;;) {
		const std::function<void(int)> *fn = nullptr;
		int n = 0;
		{
			std::unique_lock lk(mtx_);
			cv_work_.wait(lk, [&] { return stop_ || batch_ != seen; });
			if (stop_) return;
			seen = batch_;
			fn = fn_;
			n = total_;
		}
		for (;;) {
			const int i = next_.fetch_add(1, std::memory_order_relaxed);
			if (i >= n) break;
			(*fn)(i);
		}
		{
			std::lock_guard lk(mtx_);
			if (--active_ == 0) cv_done_.notify_one();
		}
	}
}

void TickPool::run(int n, const std::function<void(int)> &f) {
	if (n <= 0) return;
	if (threads_.empty() || n == 1) {
		for (int i = 0; i < n; i++) f(i);
		return;
	}
	{
		std::lock_guard lk(mtx_);
		fn_ = &f;
		total_ = n;
		next_.store(0, std::memory_order_relaxed);
		active_ = (int)threads_.size();
		++batch_;
	}
	cv_work_.notify_all();
	for (;;) {
		const int i = next_.fetch_add(1, std::memory_order_relaxed);
		if (i >= n) break;
		f(i);
	}
	std::unique_lock lk(mtx_);
	cv_done_.wait(lk, [this] { return active_ == 0; });
	fn_ = nullptr;
}

} // namespace dkv::chem
