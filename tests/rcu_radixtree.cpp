#include <stdint.h>
#include <vector>

#include <frg/rcu_radixtree.hpp>
#include <frg/std_compat.hpp>

#include <gtest/gtest.h>

struct fake_rcu_policy {
	template<typename T, typename D>
	struct obj_base {
		void retire(D d = D()) {
			auto derived = static_cast<T *>(this);
			d(derived);
		}
	};
};

using tree_type = frg::rcu_radixtree<int, frg::stl_allocator, fake_rcu_policy>;

TEST(rcu_radixtree, insert_and_find) {
	tree_type tree;

	// Keys that share the same top 60 bits (same entry_node).
	tree.insert(1, 42);
	tree.insert(2, 100);
	tree.insert(15, 7);

	auto *p0 = tree.find(1);
	auto *p1 = tree.find(2);
	auto *p2 = tree.find(15);

	ASSERT_NE(p0, nullptr);
	ASSERT_NE(p1, nullptr);
	ASSERT_NE(p2, nullptr);
	EXPECT_EQ(*p0, 42);
	EXPECT_EQ(*p1, 100);
	EXPECT_EQ(*p2, 7);

	// Keys that require different entry_nodes (different second-to-last nibble).
	tree_type tree2;
	tree2.insert(0x10, 1);
	tree2.insert(0x20, 2);

	auto *q0 = tree2.find(0x10);
	auto *q1 = tree2.find(0x20);
	ASSERT_NE(q0, nullptr);
	ASSERT_NE(q1, nullptr);
	EXPECT_EQ(*q0, 1);
	EXPECT_EQ(*q1, 2);
}

TEST(rcu_radixtree, find_missing) {
	tree_type tree;

	tree.insert(1, 42);

	EXPECT_EQ(tree.find(0), nullptr);
	EXPECT_EQ(tree.find(2), nullptr);
	EXPECT_EQ(tree.find(0xFFFF'FFFF'FFFF'FFFFULL), nullptr);
}

TEST(rcu_radixtree, find_or_insert_existing) {
	tree_type tree;

	auto [p1, inserted1] = tree.find_or_insert(5, 10);
	EXPECT_TRUE(inserted1);
	EXPECT_EQ(*p1, 10);

	auto [p2, inserted2] = tree.find_or_insert(5, 99);
	EXPECT_FALSE(inserted2);
	EXPECT_EQ(*p2, 10);
	EXPECT_EQ(p1, p2);
}

TEST(rcu_radixtree, erase) {
	tree_type tree;

	tree.insert(3, 42);
	ASSERT_NE(tree.find(3), nullptr);

	tree.erase(3);
	EXPECT_EQ(tree.find(3), nullptr);
}

TEST(rcu_radixtree, iteration) {
	tree_type tree;

	tree.insert(0, 1);
	tree.insert(1, 2);
	tree.insert(2, 3);

	int sum = 0;
	int count = 0;
	for (auto it = tree.begin(); it != tree.end(); ++it) {
		sum += *it;
		++count;
	}
	EXPECT_EQ(count, 3);
	EXPECT_EQ(sum, 6);
}

TEST(rcu_radixtree, lower_bound) {
	tree_type tree;

	EXPECT_TRUE(tree.lower_bound(0) == tree.end());

	// 1 and 7 share an entry_node, the other keys need their own.
	tree.insert(1, 10);
	tree.insert(7, 70);
	tree.insert(0x0123'4567'89AB'CDEFULL, 80);
	tree.insert(0xFFFF'FFFF'FFFF'FFFFULL, 90);

	// Exact matches and keys that fall into the gaps.
	EXPECT_EQ(tree.lower_bound(7).key(), 7u);
	EXPECT_EQ(tree.lower_bound(0).key(), 1u);
	EXPECT_EQ(*tree.lower_bound(2), 70);
	EXPECT_EQ(tree.lower_bound(8).key(), 0x0123'4567'89AB'CDEFULL);
	EXPECT_EQ(tree.lower_bound(0x0123'4567'89AB'CDF0ULL).key(), 0xFFFF'FFFF'FFFF'FFFFULL);

	// Incrementing past the largest possible key must not wrap around.
	auto it = tree.lower_bound(0xFFFF'FFFF'FFFF'FFFFULL);
	++it;
	EXPECT_TRUE(it == tree.end());
}

TEST(rcu_radixtree, lower_bound_empty_entry_node) {
	tree_type tree;

	tree.insert(0x100, 1);
	tree.insert(0x500, 2);

	// Erasure does not remove the entry_node, hence lower_bound() has to skip the
	// empty node that is left behind.
	tree.erase(0x100);

	EXPECT_EQ(tree.lower_bound(0).key(), 0x500u);
	EXPECT_EQ(tree.lower_bound(0x100).key(), 0x500u);
	EXPECT_TRUE(tree.lower_bound(0x501) == tree.end());
}

TEST(rcu_radixtree, lower_bound_deep_backtracking) {
	tree_type tree;

	// Keys that differ from zero only in nibble d yield a link_node at depth d,
	// i.e., inserting all of them builds a tree of maximal height.
	tree.insert(0, 0);
	for (unsigned int d = 0; d < 15; d++)
		tree.insert(uint64_t(1) << (64 - (d + 1) * 4), 1);

	// Erase everything but the largest key: lower_bound() now has to backtrack over
	// the full height of the tree.
	tree.erase(0);
	for (unsigned int d = 1; d < 15; d++)
		tree.erase(uint64_t(1) << (64 - (d + 1) * 4));

	EXPECT_EQ(tree.lower_bound(0).key(), uint64_t(1) << 60);
	EXPECT_TRUE(tree.lower_bound((uint64_t(1) << 60) + 1) == tree.end());
}

TEST(rcu_radixtree, iteration_across_entry_nodes) {
	tree_type tree;

	EXPECT_TRUE(tree.unsafe_begin() == tree.unsafe_end());

	tree.insert(1, 1);
	tree.insert(0x10, 2);
	tree.insert(0xFFFF'FFFF'FFFF'FFFFULL, 3);

	std::vector<uint64_t> expected{1, 0x10, 0xFFFF'FFFF'FFFF'FFFFULL};

	std::vector<uint64_t> keys;
	for (auto it = tree.begin(); it != tree.end(); ++it)
		keys.push_back(it.key());
	EXPECT_EQ(keys, expected);

	keys.clear();
	for (auto it = tree.unsafe_begin(); it != tree.unsafe_end(); ++it)
		keys.push_back(it.key());
	EXPECT_EQ(keys, expected);
}

namespace {

// Counts live allocations to check that magazines and trees free all of their nodes.
struct counting_allocator {
	void *allocate(size_t size) {
		++live;
		return operator new(size);
	}

	void deallocate(void *ptr, size_t size) {
		--live;
		operator delete(ptr, size);
	}

	static inline int live = 0;
};

using counting_tree_type = frg::rcu_radixtree<int, counting_allocator, fake_rcu_policy>;

} // namespace

TEST(rcu_radixtree, magazine_insert) {
	tree_type tree;
	tree_type::magazine magazine;

	// The first insertion needs a last-level node.
	EXPECT_FALSE(tree.find_or_insert(magazine, 1, 10));
	EXPECT_EQ(tree.find(1), nullptr);
	EXPECT_EQ(magazine.num_leaves(), 0u);
	EXPECT_EQ(magazine.num_inner(), 0u);

	magazine.refill();
	EXPECT_EQ(magazine.num_leaves(), 1u);
	EXPECT_EQ(magazine.num_inner(), 0u);

	auto ins = tree.find_or_insert(magazine, 1, 10);
	ASSERT_TRUE(ins);
	EXPECT_TRUE(ins->get<1>());
	EXPECT_EQ(*ins->get<0>(), 10);
	EXPECT_EQ(magazine.num_leaves(), 0u);

	// Keys of the same last-level node do not need nodes.
	auto same = tree.insert(magazine, 2, 20);
	ASSERT_NE(same, nullptr);
	EXPECT_EQ(*same, 20);

	// Existing entries are found without nodes.
	auto existing = tree.find_or_insert(magazine, 1, 99);
	ASSERT_TRUE(existing);
	EXPECT_FALSE(existing->get<1>());
	EXPECT_EQ(*existing->get<0>(), 10);
}

TEST(rcu_radixtree, magazine_insert_with_inner_node) {
	tree_type tree;
	tree_type::magazine magazine;

	tree.insert(1, 10);

	// A key outside of the existing last-level node needs a last-level node and an inner node.
	magazine.reserve(1, 0);
	EXPECT_EQ(tree.insert(magazine, 0x100, 20), nullptr);
	EXPECT_EQ(tree.find(0x100), nullptr);
	EXPECT_EQ(magazine.num_leaves(), 1u);

	magazine.refill();
	EXPECT_EQ(magazine.num_leaves(), 1u);
	EXPECT_EQ(magazine.num_inner(), 1u);

	auto p = tree.insert(magazine, 0x100, 20);
	ASSERT_NE(p, nullptr);
	EXPECT_EQ(*p, 20);
	EXPECT_EQ(magazine.num_leaves(), 0u);
	EXPECT_EQ(magazine.num_inner(), 0u);

	ASSERT_NE(tree.find(1), nullptr);
	EXPECT_EQ(*tree.find(1), 10);

	// The new inner node has free slots, which only need a last-level node.
	EXPECT_EQ(tree.insert(magazine, 0x200, 30), nullptr);
	magazine.refill();
	EXPECT_EQ(magazine.num_leaves(), 1u);
	EXPECT_EQ(magazine.num_inner(), 0u);
	ASSERT_NE(tree.insert(magazine, 0x200, 30), nullptr);
}

TEST(rcu_radixtree, magazine_frees_unused_nodes) {
	ASSERT_EQ(counting_allocator::live, 0);
	{
		counting_tree_type tree;
		counting_tree_type::magazine magazine;

		magazine.reserve(3, 2);
		EXPECT_EQ(magazine.num_leaves(), 3u);
		EXPECT_EQ(magazine.num_inner(), 2u);
		EXPECT_EQ(counting_allocator::live, 5);

		// reserve() only tops up.
		magazine.reserve(1, 1);
		EXPECT_EQ(counting_allocator::live, 5);

		ASSERT_NE(tree.insert(magazine, 1, 10), nullptr);
		ASSERT_NE(tree.insert(magazine, 0x100, 20), nullptr);
		EXPECT_EQ(magazine.num_leaves(), 1u);
		EXPECT_EQ(magazine.num_inner(), 1u);
		EXPECT_EQ(counting_allocator::live, 5);

		// refill() does not allocate unless an insertion failed.
		magazine.refill();
		EXPECT_EQ(counting_allocator::live, 5);
	}
	EXPECT_EQ(counting_allocator::live, 0);
}

TEST(rcu_radixtree, ensure_leaf) {
	tree_type tree;
	tree_type::magazine magazine;

	EXPECT_FALSE(tree.has_leaf(0x100));
	EXPECT_FALSE(tree.ensure_leaf(magazine, 0x100));
	EXPECT_FALSE(tree.has_leaf(0x100));

	magazine.refill();
	EXPECT_TRUE(tree.ensure_leaf(magazine, 0x100));
	EXPECT_EQ(magazine.num_leaves(), 0u);

	// Ensuring the leaf does not insert an entry but covers all keys of the last-level node.
	EXPECT_EQ(tree.find(0x100), nullptr);
	EXPECT_TRUE(tree.begin() == tree.end());
	EXPECT_TRUE(tree.has_leaf(0x100));
	EXPECT_TRUE(tree.has_leaf(0x10F));
	EXPECT_FALSE(tree.has_leaf(0x110));
	EXPECT_FALSE(tree.has_leaf(0xFF));

	// Keys with a leaf are inserted without nodes, even after they were erased.
	ASSERT_NE(tree.insert(magazine, 0x100, 1), nullptr);
	ASSERT_NE(tree.insert(magazine, 0x10F, 2), nullptr);
	tree.erase(0x100);
	tree.erase(0x10F);
	EXPECT_TRUE(tree.has_leaf(0x100));
	EXPECT_TRUE(tree.ensure_leaf(magazine, 0x100));
	ASSERT_NE(tree.insert(magazine, 0x100, 3), nullptr);
	EXPECT_EQ(*tree.find(0x100), 3);

	// A key outside of the last-level node needs an inner node as well.
	EXPECT_FALSE(tree.ensure_leaf(magazine, 0x110));
	magazine.refill();
	EXPECT_EQ(magazine.num_leaves(), 1u);
	EXPECT_EQ(magazine.num_inner(), 1u);
	EXPECT_TRUE(tree.ensure_leaf(magazine, 0x110));
	EXPECT_TRUE(tree.has_leaf(0x110));
	EXPECT_TRUE(tree.has_leaf(0x100));
	EXPECT_EQ(*tree.find(0x100), 3);
}
