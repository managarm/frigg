#include <atomic>
#include <sys/mman.h>
#include <thread>
#include <vector>

#include <frg/sharded_slab.hpp>
#include <frg/spinlock.hpp>
#include <gtest/gtest.h>

#include "poisoning.hpp"

// Plain mapping policy without over-alignment support.
struct sharded_slab_base_policy : asan_poisoning {
	void *map(size_t size) {
		void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE,
		               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED)
			return nullptr;
		asan_poisoning::poison(p, size);
		return p;
	}

	void unmap(void *p, size_t size) {
		asan_poisoning::unpoison(p, size);
		munmap(p, size);
	}
};

// The policy used by most tests: opts into over-aligned allocations with an aligned map().
struct sharded_slab_policy : sharded_slab_base_policy {
	static constexpr bool support_overaligned = true;
	using mutex_type = frg::simple_spinlock;

	using sharded_slab_base_policy::map;

	// Over-map by the alignment and trim to an aligned region.
	void *map(size_t size, size_t alignment) {
		size_t over = size + alignment;
		void *raw = mmap(nullptr, over, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (raw == MAP_FAILED)
			return nullptr;
		auto base = reinterpret_cast<uintptr_t>(raw);
		auto aligned = (base + alignment - 1) & ~(alignment - 1);
		if (aligned > base)
			munmap(reinterpret_cast<void *>(base), aligned - base);
		if (aligned + size < base + over)
			munmap(reinterpret_cast<void *>(aligned + size), (base + over) - (aligned + size));
		asan_poisoning::poison(reinterpret_cast<void *>(aligned), size);
		return reinterpret_cast<void *>(aligned);
	}
};

using domain_type = frg::sharded_slab::domain<sharded_slab_policy>;
using pool_type = frg::sharded_slab::pool<sharded_slab_policy>;

// Opts in but provides no aligned map(): over-aligned objects use the over-allocation fallback.
struct sharded_slab_fallback_policy : sharded_slab_base_policy {
	static constexpr bool support_overaligned = true;
	using mutex_type = frg::simple_spinlock;
};

using fallback_domain_type = frg::sharded_slab::domain<sharded_slab_fallback_policy>;
using fallback_pool_type = frg::sharded_slab::pool<sharded_slab_fallback_policy>;

// Check all powers of two from 2^0 to 2^30 to check whether all size classes and large allocations work.
TEST(sharded_slab, multiple_sizes) {
	domain_type dom;
	pool_type pool{&dom};

	for (int s = 0; s <= 30; s++) {
		size_t size = size_t{1} << s;
		void *obj = pool.allocate(size);
		ASSERT_NE(obj, nullptr);
		memset(obj, 0xFF, size);
		pool.deallocate(obj);
	}
}

// Allocate with alignments below chunk_boundary (slab and large paths).
TEST(sharded_slab, alignment) {
	domain_type dom;
	pool_type pool{&dom};

	for (int a = 0; a < frg::floor_log2(pool_type::chunk_boundary); a++) {
		size_t alignment = size_t{1} << a;
		for (size_t size : {alignment / 2, alignment, alignment * 2}) {
			if (!size)
				continue;
			void *obj = pool.allocate(size, alignment);
			ASSERT_NE(obj, nullptr);
			EXPECT_EQ(reinterpret_cast<uintptr_t>(obj) & (alignment - 1), uintptr_t{0});
			memset(obj, 0xFF, size);
			pool.deallocate(obj);
		}
	}
}

// Allocate with alignments at and above chunk_boundary (shared side structure).
TEST(sharded_slab, overalignment) {
	domain_type dom;
	pool_type pool{&dom};

	for (int a = frg::floor_log2(pool_type::chunk_boundary); a <= 24; a++) {
		size_t alignment = size_t{1} << a;
		for (size_t size : {alignment / 2, alignment, alignment * 2}) {
			void *obj = pool.allocate(size, alignment);
			ASSERT_NE(obj, nullptr);
			EXPECT_EQ(reinterpret_cast<uintptr_t>(obj) & (alignment - 1), uintptr_t{0});
			EXPECT_GE(pool.get_size(obj), size);
			memset(obj, 0xFF, size);
			pool.deallocate(obj);
		}
	}
}

// Over-aligned objects from one pool can be freed by another in the same domain.
TEST(sharded_slab, overaligned_cross_thread) {
	constexpr size_t count = 256;
	size_t alignment = pool_type::chunk_boundary;

	domain_type dom;
	pool_type main_pool{&dom};
	std::vector<void *> objs(count);

	for (size_t i = 0; i < count; i++) {
		objs[i] = main_pool.allocate(alignment, alignment);
		ASSERT_NE(objs[i], nullptr);
		EXPECT_EQ(reinterpret_cast<uintptr_t>(objs[i]) & (alignment - 1), uintptr_t{0});
		memset(objs[i], 0xFF, alignment);
	}
	std::thread t([&] {
		pool_type thread_pool{&dom};
		for (size_t i = 0; i < count; i++)
			thread_pool.deallocate(objs[i]);
	});
	t.join();
}

// Over-aligned objects fall back to over-allocation when map() has no aligned overload.
TEST(sharded_slab, overalignment_fallback) {
	fallback_domain_type dom;
	fallback_pool_type pool{&dom};

	for (int a = frg::floor_log2(fallback_pool_type::chunk_boundary); a <= 22; a++) {
		size_t alignment = size_t{1} << a;
		for (size_t size : {alignment / 2, alignment, alignment * 2}) {
			void *obj = pool.allocate(size, alignment);
			ASSERT_NE(obj, nullptr);
			EXPECT_EQ(reinterpret_cast<uintptr_t>(obj) & (alignment - 1), uintptr_t{0});
			EXPECT_GE(pool.get_size(obj), size);
			memset(obj, 0xFF, size);
			pool.deallocate(obj);
		}
	}
}

// Without opt-in, normal allocations still work but over-aligned requests fail.
TEST(sharded_slab, overaligned_unsupported) {
	frg::sharded_slab::pool<sharded_slab_base_policy> pool;

	void *p = pool.allocate(128);
	ASSERT_NE(p, nullptr);
	pool.deallocate(p);

	EXPECT_EQ(pool.allocate(128, pool_type::chunk_boundary), nullptr);
}

// Sizes close to SIZE_MAX fail instead of wrapping around to a small mapping.
TEST(sharded_slab, size_overflow) {
	domain_type dom;
	pool_type pool{&dom};
	EXPECT_EQ(pool.allocate(SIZE_MAX - 100), nullptr);
	EXPECT_EQ(pool.allocate(SIZE_MAX - pool_type::page_size - 100), nullptr);

	fallback_domain_type fallback_dom;
	fallback_pool_type fallback_pool{&fallback_dom};
	size_t boundary = fallback_pool_type::chunk_boundary;
	EXPECT_EQ(fallback_pool.allocate(SIZE_MAX - boundary - 100), nullptr);
	EXPECT_EQ(fallback_pool.allocate(SIZE_MAX - boundary - 100, boundary), nullptr);
}

// Allocate enough objects to exhaust one chunk.
TEST(sharded_slab, exhaust_chunk) {
	constexpr size_t count = 20000;

	domain_type dom;
	pool_type pool{&dom};
	std::vector<void *> objs(count);

	for (size_t i = 0; i < 5; ++i) {
		for (size_t i = 0; i < count; i++) {
			objs[i] = pool.allocate(128);
			ASSERT_NE(objs[i], nullptr);
			memset(objs[i], 0xFF, 128);
		}
		for (size_t i = 0; i < count; i++)
			pool.deallocate(objs[i]);
	}
}

TEST(sharded_slab, pointer_uniqueness) {
	constexpr size_t count = 1000;

	domain_type dom;
	pool_type pool{&dom};
	std::vector<void *> objs(count);

	for (size_t i = 0; i < 5; ++i) {
		for (size_t i = 0; i < count; i++) {
			objs[i] = pool.allocate(128);
			ASSERT_NE(objs[i], nullptr);
			memset(objs[i], 0xFF, 128);
		}
		for (size_t i = 0; i < count; i++) {
			for (size_t j = i + 1; j < count; j++) {
				EXPECT_NE(objs[i], objs[j]);
			}
		}
		for (size_t i = 0; i < count; i++)
			pool.deallocate(objs[i]);
	}
}

TEST(sharded_slab, cross_thread_deallocation) {
	constexpr size_t count = 20000;

	domain_type dom;
	pool_type main_pool{&dom};
	std::vector<void *> objs(count);

	for (size_t i = 0; i < 5; ++i) {
		// Allocate in main thread + free in another thread.
		for (size_t i = 0; i < count; i++) {
			objs[i] = main_pool.allocate(128);
			ASSERT_NE(objs[i], nullptr);
			memset(objs[i], 0xFF, 128);
		}
		std::thread t([&] {
			pool_type thread_pool{&dom};
			for (size_t i = 0; i < count; i++)
				thread_pool.deallocate(objs[i]);
		});
		t.join();

		// Allocate in main thread + free in main thread.
		for (size_t i = 0; i < count; i++) {
			objs[i] = main_pool.allocate(128);
			ASSERT_NE(objs[i], nullptr);
			memset(objs[i], 0xFF, 128);
		}
		for (size_t i = 0; i < count; i++)
			main_pool.deallocate(objs[i]);
	}
}

// Policy with per-pool state that counts the bytes that it maps.
struct counting_policy : sharded_slab_base_policy {
	size_t *mapped = nullptr;

	void *map(size_t size) {
		*mapped += size;
		return sharded_slab_base_policy::map(size);
	}

	void unmap(void *p, size_t size) {
		*mapped -= size;
		sharded_slab_base_policy::unmap(p, size);
	}
};

// Large objects return to the policy of the pool that allocated them.
TEST(sharded_slab, large_free_through_owner_policy) {
	size_t owner_mapped = 0;
	size_t other_mapped = 0;
	frg::sharded_slab::pool<counting_policy> owner_pool{counting_policy{{}, &owner_mapped}};
	frg::sharded_slab::pool<counting_policy> other_pool{counting_policy{{}, &other_mapped}};

	void *obj = owner_pool.allocate(size_t{1} << 20);
	ASSERT_NE(obj, nullptr);
	EXPECT_GT(owner_mapped, size_t{0});

	other_pool.deallocate(obj);
	EXPECT_EQ(owner_mapped, size_t{0});
	EXPECT_EQ(other_mapped, size_t{0});
}

// Policy that places pools into the given shard.
struct sharded_counting_policy : counting_policy {
	uint32_t shard = 0;

	uint32_t shard_id() const {
		return shard;
	}
};

static_assert(frg::sharded_slab::sharded_policy<sharded_counting_policy>);
static_assert(!frg::sharded_slab::sharded_policy<counting_policy>);

// Pools of a shard free each other's objects like the owner, which reuses them right away.
TEST(sharded_slab, shard_frees_like_owner) {
	size_t mapped = 0;
	frg::sharded_slab::pool<sharded_counting_policy> first_pool{sharded_counting_policy{{{}, &mapped}, 0}};
	frg::sharded_slab::pool<sharded_counting_policy> second_pool{sharded_counting_policy{{{}, &mapped}, 0}};
	frg::sharded_slab::pool<sharded_counting_policy> other_pool{sharded_counting_policy{{{}, &mapped}, 1}};

	void *a = first_pool.allocate(64);
	void *b = first_pool.allocate(64);
	ASSERT_NE(a, nullptr);
	ASSERT_NE(b, nullptr);
	second_pool.deallocate(a);
	EXPECT_EQ(first_pool.allocate(64), a);

	void *c = second_pool.allocate(64);
	ASSERT_NE(c, nullptr);
	first_pool.deallocate(c);
	EXPECT_EQ(second_pool.allocate(64), c);

	// Threaded deallocations only reach the owner once it refreshes the chunk.
	other_pool.deallocate(a);
	void *d = first_pool.allocate(64);
	EXPECT_NE(d, a);

	first_pool.deallocate(b);
	first_pool.deallocate(d);
	second_pool.deallocate(c);
}

// Destroying a pool unmaps its ACTIVE, PENDING and INACTIVE chunks.
TEST(sharded_slab, destructor_unmaps_chunks) {
	size_t mapped = 0;
	size_t other_mapped = 0;
	frg::sharded_slab::pool<counting_policy> other_pool{counting_policy{{}, &other_mapped}};

	{
		frg::sharded_slab::pool<counting_policy> pool{counting_policy{{}, &mapped}};

		constexpr size_t size = 64;
		constexpr size_t count = 4 * (decltype(pool)::chunk_size / size);
		std::vector<void *> objs;
		for (size_t i = 0; i < count; i++) {
			void *obj = pool.allocate(size);
			ASSERT_NE(obj, nullptr);
			objs.push_back(obj);
		}
		void *other_size = pool.allocate(1000);
		ASSERT_NE(other_size, nullptr);
		void *large = pool.allocate(size_t{1} << 20);
		ASSERT_NE(large, nullptr);

		// Free some objects through another pool such that chunks become PENDING
		// and keep a few objects on the threaded free lists of INACTIVE chunks.
		for (size_t i = 0; i < count; i++) {
			if ((i < count / 2 && i % 2) || i % 1024 == 1000) {
				other_pool.deallocate(objs[i]);
			} else {
				pool.deallocate(objs[i]);
			}
		}
		other_pool.deallocate(other_size);
		pool.deallocate(large);
	}
	EXPECT_EQ(mapped, size_t{0});
	EXPECT_EQ(other_mapped, size_t{0});
}

// Memory that is freed partly by the owner and partly by other pools is reused,
// even for large objects that only fit a few times into each chunk.
TEST(sharded_slab, reuse_after_mixed_deallocation) {
	size_t mapped = 0;
	size_t other_mapped = 0;
	frg::sharded_slab::pool<counting_policy> pool{counting_policy{{}, &mapped}};
	frg::sharded_slab::pool<counting_policy> other_pool{counting_policy{{}, &other_mapped}};

	constexpr size_t size = decltype(pool)::policy_traits::max_bucket_size;
	constexpr size_t count = 64;
	constexpr size_t rounds = 100;

	size_t mapped_after_first_round = 0;
	std::vector<void *> objs;
	for (size_t r = 0; r < rounds; r++) {
		for (size_t i = 0; i < count; i++) {
			void *obj = pool.allocate(size);
			ASSERT_NE(obj, nullptr);
			objs.push_back(obj);
		}
		for (size_t i = 0; i < count; i++)
			(i % 2 ? other_pool : pool).deallocate(objs[i]);
		objs.clear();

		if (!r)
			mapped_after_first_round = mapped;
	}
	EXPECT_LE(mapped, 2 * mapped_after_first_round);
	EXPECT_EQ(other_mapped, size_t{0});
}

TEST(sharded_slab, reallocate) {
	domain_type dom;
	pool_type pool{&dom};

	size_t delta = 15;
	std::array<size_t, 2> sizes = {256 - delta, 1024 * 1024 - delta};

	for (size_t size : sizes) {
		void *p = pool.reallocate(nullptr, size);
		ASSERT_NE(p, nullptr);
		memset(p, 0x42, size);

		// Grow by small amount.
		size_t grow_size = size + delta;
		void *p_grow = pool.reallocate(p, grow_size);
		ASSERT_NE(p_grow, nullptr);
		memset(static_cast<unsigned char *>(p_grow) + size, 0x42, grow_size - size);
		for(size_t i = 0; i < grow_size; ++i) {
			EXPECT_EQ(static_cast<unsigned char *>(p_grow)[i], 0x42);
		}

		// Shrink in place.
		void *p_shrink = pool.reallocate(p_grow, size / 2);
		EXPECT_EQ(p_shrink, p_grow);

		pool.reallocate(p_shrink, 0);
	}

	for (size_t size : sizes) {
		void *p = pool.reallocate(nullptr, size);
		ASSERT_NE(p, nullptr);
		memset(p, 0x42, size);

		// Grow by large amount.
		size_t grow_size = 3 * size;
		void *p_grow = pool.reallocate(p, grow_size);
		ASSERT_NE(p_grow, nullptr);
		memset(static_cast<unsigned char *>(p_grow) + size, 0x42, grow_size - size);
		for(size_t i = 0; i < grow_size; ++i) {
			EXPECT_EQ(static_cast<unsigned char *>(p_grow)[i], 0x42);
		}

		// Shrink in place.
		void *p_shrink = pool.reallocate(p_grow, size / 2);
		EXPECT_EQ(p_shrink, p_grow);

		pool.reallocate(p_shrink, 0);
	}
}

TEST(sharded_slab, get_size) {
	domain_type dom;
	pool_type pool{&dom};

	EXPECT_EQ(pool.get_size(nullptr), 0);

	size_t small_size = 127;
	void *p_small = pool.allocate(small_size);
	EXPECT_GE(pool.get_size(p_small), small_size);
	pool.deallocate(p_small);

	size_t large_size = 1024 * 1024 - 1;
	void *p_large = pool.allocate(large_size);
	EXPECT_GE(pool.get_size(p_large), large_size);
	pool.deallocate(p_large);
}

struct poison_policy : sharded_slab_base_policy {
	static inline std::vector<std::pair<uintptr_t, uintptr_t>> ranges;

	void clear_range(uintptr_t start, uintptr_t end) {
		std::vector<std::pair<uintptr_t, uintptr_t>> new_ranges;
		for (const auto &r : ranges) {
			if (r.second <= start || r.first >= end) {
				// No overlap.
				new_ranges.push_back(r);
			} else {
				// Overlap.
				if (r.first < start)
					new_ranges.emplace_back(r.first, start);
				if (r.second > end)
					new_ranges.emplace_back(end, r.second);
			}
		}
		ranges = std::move(new_ranges);
	}

	void poison(void *p, size_t size) {
		asan_poisoning::poison(p, size);
		uintptr_t address = reinterpret_cast<uintptr_t>(p);
		clear_range(address, address + size);
	}

	void unpoison(void *p, size_t size) {
		asan_poisoning::unpoison(p, size);
		uintptr_t address = reinterpret_cast<uintptr_t>(p);
		clear_range(address, address + size);
		ranges.emplace_back(address, address + size);
	}

	void unpoison_expand(void *p, size_t size) {
		asan_poisoning::unpoison_expand(p, size);
		uintptr_t address = reinterpret_cast<uintptr_t>(p);
		clear_range(address, address + size);
		ranges.emplace_back(address, address + size);
	}
};

TEST(sharded_slab, poisoning) {
	frg::sharded_slab::pool<poison_policy> pool;

	// Range must be unpoisoned after allocate().
	size_t size = 128;
	void *p = pool.allocate(size);
	auto address = reinterpret_cast<uintptr_t>(p);
	bool exact_match = std::any_of(
		poison_policy::ranges.begin(),
		poison_policy::ranges.end(),
		[&] (const auto &r) {
			return r.first == address && r.second == address + size;
		}
	);
	EXPECT_TRUE(exact_match);

	// Range must be poisoned after allocate().
	pool.deallocate(p);
	// Note: Ideally we would be able to test for non-overlap here.
	//       However, that is not possible since the freelists are always unpoisoned.
	exact_match = std::any_of(
		poison_policy::ranges.begin(),
		poison_policy::ranges.end(),
		[&] (const auto &r) {
			return r.first == address && r.second == address + size;
		}
	);
	EXPECT_FALSE(exact_match);
}

struct trace_policy : sharded_slab_base_policy {
	static inline std::vector<uint8_t> buffer;

	bool enable_trace() { return true; }

	void output_trace(void *buf, size_t size) {
		const uint8_t *b = static_cast<const uint8_t *>(buf);
		buffer.insert(buffer.end(), b, b + size);
	}

	template<typename F>
	void walk_stack(F fn) {
		fn(0x1234);
	}
};

TEST(sharded_slab, tracing) {
	frg::sharded_slab::pool<trace_policy> pool;
	uint64_t word;

	// Verify trace of allocation.
	void *p = pool.allocate(128);

	// Expected: 'a' (1) + ptr (8) + size (8) + stack (8) + term (8) = 33 bytes.
	ASSERT_EQ(trace_policy::buffer.size(), 33);
	EXPECT_EQ(trace_policy::buffer[0], 'a');

	memcpy(&word, &trace_policy::buffer[1], 8);
	EXPECT_EQ(word, reinterpret_cast<uintptr_t>(p));

	memcpy(&word, &trace_policy::buffer[9], 8);
	EXPECT_EQ(word, 128);

	memcpy(&word, &trace_policy::buffer[17], 8);
	EXPECT_EQ(word, 0x1234);

	memcpy(&word, &trace_policy::buffer[25], 8);
	EXPECT_EQ(word, 0xA5A5A5A5A5A5A5A5ULL);

	// Verify trace of deallocation.
	trace_policy::buffer.clear();
	pool.deallocate(p);

	// Expected: 'f' (1) + ptr (8) + stack (8) + term (8) = 25 bytes.
	ASSERT_EQ(trace_policy::buffer.size(), 25);
	EXPECT_EQ(trace_policy::buffer[0], 'f');

	memcpy(&word, &trace_policy::buffer[1], 8);
	EXPECT_EQ(word, reinterpret_cast<uintptr_t>(p));

	memcpy(&word, &trace_policy::buffer[9], 8);
	EXPECT_EQ(word, 0x1234);

	memcpy(&word, &trace_policy::buffer[17], 8);
	EXPECT_EQ(word, 0xA5A5A5A5A5A5A5A5ULL);
}
