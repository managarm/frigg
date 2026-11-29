#include <stdint.h>

#include <frg/allocation.hpp>
#include <frg/std_compat.hpp>

#include <gtest/gtest.h>

TEST(size_overflow, construct_n) {
	frg::stl_allocator allocator;
	EXPECT_DEATH((void)frg::construct_n<uint64_t>(allocator, SIZE_MAX / 4), "overflows");
}
