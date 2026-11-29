#include <stdint.h>

#include <frg/allocation.hpp>
#include <frg/dyn_array.hpp>
#include <frg/small_vector.hpp>
#include <frg/std_compat.hpp>
#include <frg/vector.hpp>

#include <gtest/gtest.h>

TEST(size_overflow, construct_n) {
	frg::stl_allocator allocator;
	EXPECT_DEATH((void)frg::construct_n<uint64_t>(allocator, SIZE_MAX / 4), "overflows");
}

TEST(size_overflow, vector) {
	EXPECT_DEATH(({
		frg::vector<char, frg::stl_allocator> v;
		v.resize(SIZE_MAX / 2 + 1);
	}), "overflows");
	EXPECT_DEATH(({
		frg::vector<uint64_t, frg::stl_allocator> v;
		v.resize(SIZE_MAX / 8);
	}), "overflows");
}

TEST(size_overflow, small_vector) {
	EXPECT_DEATH(({
		frg::small_vector<char, 4, frg::stl_allocator> v;
		v.resize(SIZE_MAX / 2 + 1);
	}), "overflows");
	EXPECT_DEATH(({
		frg::small_vector<uint64_t, 4, frg::stl_allocator> v;
		v.resize(SIZE_MAX / 8);
	}), "overflows");
}

TEST(size_overflow, dyn_array) {
	EXPECT_DEATH((frg::dyn_array<uint64_t, frg::stl_allocator>{SIZE_MAX / 4}), "overflows");
}
