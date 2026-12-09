#ifndef FRG_RCU_RADIXTREE_HPP
#define FRG_RCU_RADIXTREE_HPP

#include <stdint.h>
#include <atomic>
#include <new>
#include <frg/allocation.hpp>
#include <frg/eternal.hpp>
#include <frg/macros.hpp>
#include <frg/optional.hpp>
#include <frg/tuple.hpp>
#include <frg/rcu.hpp>

namespace frg FRG_VISIBILITY {

template<typename T, typename Allocator, rcu_policy Rcu>
struct rcu_radixtree {
private:
	static constexpr unsigned int ll = 15;

	uint64_t pfx_of(uint64_t k, unsigned int d) {
		// Depth zero can occur for root nodes. In this case, zero is the correctly masked prefix
		// such that all possible keys are considered to be below the root node.
		if (!d)
			return 0;
		return k & (uint64_t(-1) << (64 - d * 4));
	}

	unsigned int idx_of(uint64_t k, unsigned int d) {
		return (k >> (64 - (d + 1) * 4) & 0xF);
	}

	struct link_node;
	struct entry_node;

	struct node {
		uint64_t prefix;
		unsigned int depth;
		link_node *parent;
	};

	struct link_node
	: node, Rcu::template obj_base<link_node, destruct_with_allocator<Allocator>> {
		std::atomic<node *> links[16];
	};

	struct entry_node
	: node, Rcu::template obj_base<entry_node, destruct_with_allocator<Allocator>> {
		std::atomic<uint16_t> mask;
		aligned_storage<sizeof(T), alignof(T)> entries[16];
	};

public:
	// Holds nodes for insertions that must not allocate (e.g., because they run under a lock).
	// An insertion takes at most one last-level node and one inner node.
	struct magazine {
		friend struct rcu_radixtree;

		explicit magazine(Allocator allocator = Allocator())
		: allocator_{std::move(allocator)} { }

		magazine(const magazine &) = delete;

		~magazine() {
			while(leaves_) {
				auto b = leaves_;
				leaves_ = b->next;
				allocator_.deallocate(b, sizeof(entry_node));
			}
			while(inner_) {
				auto b = inner_;
				inner_ = b->next;
				allocator_.deallocate(b, sizeof(link_node));
			}
		}

		magazine &operator= (const magazine &) = delete;

		// Number of last-level nodes that the magazine holds.
		size_t num_leaves() const {
			return num_leaves_;
		}

		// Number of inner nodes that the magazine holds.
		size_t num_inner() const {
			return num_inner_;
		}

		// Allocates nodes until the magazine holds at least the given numbers of them.
		void reserve(size_t leaves, size_t inner) {
			while(num_leaves_ < leaves) {
				leaves_ = new (allocator_.allocate(sizeof(entry_node))) block{leaves_};
				num_leaves_++;
			}
			while(num_inner_ < inner) {
				inner_ = new (allocator_.allocate(sizeof(link_node))) block{inner_};
				num_inner_++;
			}
		}

		// Allocates the nodes that the last failed insertion was missing.
		void refill() {
			reserve(std::exchange(wanted_leaves_, 0), std::exchange(wanted_inner_, 0));
		}

	private:
		// Nodes are held as raw memory. They are constructed when an insertion takes them.
		struct block {
			block *next;
		};

		// Returns true if the magazine holds the given numbers of nodes.
		// Otherwise, refill() allocates the missing ones.
		bool require_(size_t leaves, size_t inner) {
			if(num_leaves_ >= leaves && num_inner_ >= inner)
				return true;
			wanted_leaves_ = leaves;
			wanted_inner_ = inner;
			return false;
		}

		entry_node *take_leaf_() {
			auto b = leaves_;
			leaves_ = b->next;
			num_leaves_--;
			return new (b) entry_node();
		}

		link_node *take_inner_() {
			auto b = inner_;
			inner_ = b->next;
			num_inner_--;
			return new (b) link_node();
		}

		Allocator allocator_;
		block *leaves_ = nullptr;
		block *inner_ = nullptr;
		size_t num_leaves_ = 0;
		size_t num_inner_ = 0;
		size_t wanted_leaves_ = 0;
		size_t wanted_inner_ = 0;
	};

	constexpr rcu_radixtree(Allocator allocator = Allocator())
	: _allocator{std::move(allocator)}, _root{nullptr} {}

	rcu_radixtree(const rcu_radixtree &) = delete;

	~rcu_radixtree() {
		node *n = _root;
		_root = nullptr;

		while(n) {
			node *tn = nullptr;
			if(n->depth == ll) {
				auto cn = static_cast<entry_node *>(n);

				auto mask = cn->mask.load(std::memory_order_relaxed);
				for(int idx = 0; idx < 16; ++idx) {
					if(!(mask & (uint16_t(1) << idx)))
						continue;
					auto p = std::launder(reinterpret_cast<T *>(cn->entries[idx].buffer));
					p->~T();
				}

				tn = cn->parent;
				cn->retire({_allocator});
			}else{
				auto cn = static_cast<link_node *>(n);

				// If this link_node still has children, delete them first.
				for(int idx = 0; idx < 16; ++idx) {
					if(cn->links[idx]) {
						tn = cn->links[idx];
						cn->links[idx] = nullptr;
						break;
					}
				}

				// When this link_node has no children left, delete it.
				if(!tn) {
					tn = cn->parent;
					cn->retire({_allocator});
				}
			}
			n = tn;
		}
	}

	rcu_radixtree &operator= (const rcu_radixtree &) = delete;

	T *find(uint64_t k) {
		auto n = _root.load(std::memory_order_acquire);
		while(true) {
			if(!n)
				return nullptr;
			if(pfx_of(k, n->depth) != n->prefix)
				return nullptr;

			auto idx = idx_of(k, n->depth);
			if(n->depth == ll) {
				auto cn = static_cast<entry_node *>(n);
				auto mask = cn->mask.load(std::memory_order_acquire);
				if(!(mask & (uint16_t(1) << idx)))
					return nullptr;
				return std::launder(reinterpret_cast<T *>(cn->entries[idx].buffer));
			}else{
				auto cn = static_cast<link_node *>(n); 
				n = cn->links[idx].load(std::memory_order_acquire);
			}
		}
	}

	template<typename... Args>
	tuple<T *, bool> find_or_insert(uint64_t k, Args &&... args) {
		magazine m{_allocator};
		auto n = realize_leaf_(m, k);
		while(!n) {
			m.refill();
			n = realize_leaf_(m, k);
		}
		return emplace_entry_(n, k, std::forward<Args>(args)...);
	}

	// Like find_or_insert() above but takes nodes from the magazine instead of allocating them.
	// Returns null_opt (leaving the tree unchanged) if the magazine lacks nodes; see magazine::refill().
	template<typename... Args>
	optional<tuple<T *, bool>> find_or_insert(magazine &m, uint64_t k, Args &&... args) {
		auto n = realize_leaf_(m, k);
		if(!n)
			return null_opt;
		return emplace_entry_(n, k, std::forward<Args>(args)...);
	}

	template<typename... Args>
	T *insert(uint64_t k, Args &&... args) {
		auto ins = find_or_insert(k, std::forward<Args>(args)...);
		FRG_ASSERT(ins.template get<1>());
		return ins.template get<0>();
	}

	// Like insert() above but takes nodes from the magazine instead of allocating them.
	// Returns null (leaving the tree unchanged) if the magazine lacks nodes; see magazine::refill().
	template<typename... Args>
	T *insert(magazine &m, uint64_t k, Args &&... args) {
		auto ins = find_or_insert(m, k, std::forward<Args>(args)...);
		if(!ins)
			return nullptr;
		FRG_ASSERT(ins->template get<1>());
		return ins->template get<0>();
	}

	// Makes sure that the leaf (last-level node) covering k exists, so insertions of k do not need nodes.
	// This remains true until the tree is destroyed since last-level nodes are never removed.
	// Returns false (leaving the tree unchanged) if the magazine lacks nodes; see magazine::refill().
	bool ensure_leaf(magazine &m, uint64_t k) {
		return realize_leaf_(m, k);
	}

	// Returns true if the leaf covering k exists, i.e., insertions of k do not need nodes.
	// Like find(), this is RCU-safe.
	bool has_leaf(uint64_t k) {
		auto n = _root.load(std::memory_order_acquire);
		while(true) {
			if(!n)
				return false;
			if(pfx_of(k, n->depth) != n->prefix)
				return false;
			if(n->depth == ll)
				return true;

			auto cn = static_cast<link_node *>(n);
			n = cn->links[idx_of(k, n->depth)].load(std::memory_order_acquire);
		}
	}

private:
	// Returns the last-level node that covers k. If the node does not exist yet, it is created
	// from the nodes of the magazine; returns null (leaving the tree unchanged) if those are missing.
	entry_node *realize_leaf_(magazine &m, uint64_t k) {
		// p will be the node that we insert into.
		link_node *p = nullptr;
		node *s = _root.load(std::memory_order_acquire);
		while(true) {
			// First case: We insert a last-level node into an inner node.
			if(!s) {
//				std::cout << "Case 1" << std::endl;
				if(!m.require_(1, 0))
					return nullptr;
				auto n = m.take_leaf_();
				n->prefix = pfx_of(k, ll);
				n->depth = ll;
				n->parent = p;
				n->mask.store(0, std::memory_order_relaxed);

				if(p) {
					auto cp = static_cast<link_node *>(p);
					cp->links[idx_of(k, p->depth)].store(n, std::memory_order_release);
				}else{
					_root.store(n, std::memory_order_release);
				}
				return n;
			}

			// Second case: We insert a new inner node and a last-level node.
			// s is the sibling of the new last-level node.
			if(pfx_of(k, s->depth) != s->prefix) {
//				std::cout << "Case 2" << std::endl;
				if(!m.require_(1, 1))
					return nullptr;
				auto n = m.take_leaf_();
				auto r = m.take_inner_();

				n->prefix = pfx_of(k, ll);
				n->depth = ll;
				n->parent = r;
				n->mask.store(0, std::memory_order_relaxed);

				s->parent = r;

				// Determine the common prefix of k and s->prefix.
				unsigned int d = 0;
				while(pfx_of(k, d + 1) == pfx_of(s->prefix, d + 1))
					d++;
				FRG_ASSERT(!p || d > p->depth);
				FRG_ASSERT(d < s->depth);
				FRG_ASSERT(idx_of(k, d) != idx_of(s->prefix, d));
//				std::cout << "d = " << d << std::endl;

				r->prefix = pfx_of(k, d);
				r->depth = d;
				r->parent = p;
				for(int i = 0; i < 16; ++i)
					r->links[i].store(nullptr, std::memory_order_relaxed);
				r->links[idx_of(k, d)].store(n, std::memory_order_relaxed);
				r->links[idx_of(s->prefix, d)].store(s, std::memory_order_relaxed);
//				std::cout << "idx: " << idx_of(k, d) << " and " << idx_of(s->prefix, d) << std::endl;

				if(p) {
					auto cp = static_cast<link_node *>(p);
					cp->links[idx_of(k, p->depth)].store(r, std::memory_order_release);
				}else{
					_root.store(r, std::memory_order_release);
				}
				return n;
			}

			// Third case: The last-level node exists already.
			auto idx = idx_of(k, s->depth);
			if(s->depth == ll) {
//				std::cout << "Case 3" << std::endl;
				return static_cast<entry_node *>(s);
			}else{
				auto cs = static_cast<link_node *>(s);
				p = cs;
				s = static_cast<node *>(cs->links[idx].load(std::memory_order_acquire));
			}
		}
	}

	// Returns the entry for k in the last-level node n. The entry is constructed if it does not exist yet.
	template<typename... Args>
	tuple<T *, bool> emplace_entry_(entry_node *n, uint64_t k, Args &&... args) {
		auto idx = idx_of(k, ll);
		auto mask = n->mask.load(std::memory_order_acquire);
		if(mask & (uint16_t(1) << idx))
			return {std::launder(reinterpret_cast<T *>(n->entries[idx].buffer)), false};

		auto entry = new (n->entries[idx].buffer) T{std::forward<Args>(args)...};

		n->mask.store(mask | (uint16_t(1) << idx), std::memory_order_release);
		return {entry, true};
	}

public:
	void erase(uint64_t k) {
		auto n = _root.load(std::memory_order_acquire);
		while(true) {
			FRG_ASSERT(n);
			FRG_ASSERT(pfx_of(k, n->depth) == n->prefix);

			auto idx = idx_of(k, n->depth);
			if(n->depth == ll) {
				auto cn = static_cast<entry_node *>(n);
				auto mask = cn->mask.load(std::memory_order_acquire);
				FRG_ASSERT(mask & (uint16_t(1) << idx));

				cn->mask.store(mask & ~(uint16_t(1) << idx), std::memory_order_release);
				auto p = std::launder(reinterpret_cast<T *>(cn->entries[idx].buffer));
				p->~T();
				return;
			}else{
				auto cn = static_cast<link_node *>(n);
				n = static_cast<node *>(cn->links[idx].load(std::memory_order_acquire));
			}
		}
	}

private:
	// Helper function for iteration.
	static entry_node *first_leaf(node *n) {
		if(!n)
			return nullptr;
		while(true) {
			if(n->depth == ll)
				return static_cast<entry_node *>(n);

			auto cn = static_cast<link_node *>(n);

			node *m = nullptr;
			for(unsigned int idx = 0; idx < 16; idx++) {
				m = cn->links[idx].load(std::memory_order_relaxed);
				if(m)
					break;
			}
			FRG_ASSERT(m);
			n = m;
		}
	}

	// Helper function for iteration.
	static entry_node *next_leaf(node *n) {
		while(true) {
			auto p = n->parent;
			if(!p)
				return nullptr;

			// Find the index of n in its parent.
			unsigned int pidx;
			for(pidx = 0; pidx < 16; pidx++) {
				if(n == p->links[pidx].load(std::memory_order_relaxed))
					break;
			}
			FRG_ASSERT(pidx < 16);

			// Check if there is a sibling.
			for(unsigned int idx = pidx + 1; idx < 16; idx++) {
				auto m = p->links[idx].load(std::memory_order_relaxed);
				if(m)
					return first_leaf(m);
			}

			n = p;
		}
	}

public:
	// Note: The unsafe_iterator interface is *not* safe in the presence of concurrent modification.
	//       Only use this interface while there are no concurrent writers.
	struct unsafe_iterator {
		explicit unsafe_iterator()
		: _n{nullptr}, _idx{16} { }

		explicit unsafe_iterator(entry_node *n, unsigned int idx)
		: _n{n}, _idx{idx} { }

		void operator++ () {
			FRG_ASSERT(_idx < 16);
			_idx++;

			while(true) {
				// Try to find a present entry.
				auto mask = _n->mask.load(std::memory_order_relaxed);
				while(_idx < 16) {
					if(mask & (1 << _idx))
						return;
					_idx++;
				}

				// Inspect the next leaf instead.
				_n = next_leaf(_n);
				if(!_n)
					return;
				_idx = 0;
			}
		}

		T &operator* () {
			return *std::launder(reinterpret_cast<T *>(_n->entries[_idx].buffer));
		}
		T *operator-> () {
			return std::launder(reinterpret_cast<T *>(_n->entries[_idx].buffer));
		}

		bool operator== (const unsafe_iterator &other) const {
			return _n == other._n && _idx == other._idx;
		}
		bool operator!= (const unsafe_iterator &other) const {
			return !(*this == other);
		}

		uint64_t key() const {
			FRG_ASSERT(_idx < 16);
			return _n->prefix | _idx;
		}

	private:
		entry_node *_n;
		unsigned int _idx;
	};

	unsafe_iterator unsafe_begin() {
		auto n = first_leaf(_root.load(std::memory_order_relaxed));
		while(true) {
			if(!n)
				return unsafe_iterator{};

			// Try to find a present entry.
			for(unsigned int idx = 0; idx < 16; idx++) {
				if(n->mask.load(std::memory_order_relaxed) & (1 << idx))
					return unsafe_iterator{n, idx};
			}

			n = next_leaf(n);
		}
	}

	unsafe_iterator unsafe_end() {
		return unsafe_iterator{};
	}

	// RCU-safe iterator.
	struct iterator {
		explicit iterator()
		: _tree{nullptr}, _n{nullptr}, _idx{16} { }

		explicit iterator(rcu_radixtree *tree, entry_node *n, unsigned int idx)
		: _tree{tree}, _n{n}, _idx{idx} { }

		void operator++ () {
			FRG_ASSERT(_idx < 16);

			// The remainder of this leaf can be scanned without descending again.
			auto mask = _n->mask.load(std::memory_order_acquire);
			for(unsigned int idx = _idx + 1; idx < 16; idx++) {
				if(mask & (uint16_t(1) << idx)) {
					_idx = idx;
					return;
				}
			}

			// Leaving the leaf does require a fresh descent (the links above it can change).
			auto last = _n->prefix | 0xF;
			if(last == uint64_t(-1)) {
				*this = iterator{};
				return;
			}
			*this = _tree->lower_bound(last + 1);
		}

		T &operator* () {
			return *std::launder(reinterpret_cast<T *>(_n->entries[_idx].buffer));
		}
		T *operator-> () {
			return std::launder(reinterpret_cast<T *>(_n->entries[_idx].buffer));
		}

		bool operator== (const iterator &other) const {
			return _n == other._n && _idx == other._idx;
		}
		bool operator!= (const iterator &other) const {
			return !(*this == other);
		}

		uint64_t key() const {
			FRG_ASSERT(_idx < 16);
			return _n->prefix | _idx;
		}

	private:
		rcu_radixtree *_tree;
		entry_node *_n;
		unsigned int _idx;
	};

	iterator begin() {
		return lower_bound(0);
	}

	iterator end() {
		return iterator{};
	}

	// Returns an iterator to the first entry with a key >= k, or end().
	// Like find(), this is RCU-safe.
	iterator lower_bound(uint64_t k) {
		// Path of link nodes from the root, together with the index we descended into.
		// Link nodes have depths in [0, ll) and depths increase strictly along a path,
		// hence at most ll link nodes can occur.
		struct { link_node *node; unsigned int idx; } path[ll];
		unsigned int height = 0;

		auto n = _root.load(std::memory_order_acquire);
		// Lower bound that applies below the current node.
		// Raised to a subtree's prefix whenever we enter a subtree that lies entirely above k.
		auto bound = k;

		while(true) {
			// Descend along bound, looking for the first entry that is not below it.
			while(n) {
				if(pfx_of(bound, n->depth) != n->prefix) {
					// n's range is entirely below bound: backtrack.
					if(bound > n->prefix)
						break;
					// n's range is entirely above bound: descend to n's leftmost entry.
					bound = n->prefix;
				}

				if(n->depth == ll) {
					auto cn = static_cast<entry_node *>(n);
					auto mask = cn->mask.load(std::memory_order_acquire);
					for(unsigned int idx = idx_of(bound, ll); idx < 16; idx++) {
						if(mask & (uint16_t(1) << idx))
							return iterator{this, cn, idx};
					}
					// Erasure does not remove empty nodes, so this leaf can be exhausted.
					break;
				}

				auto cn = static_cast<link_node *>(n);
				auto idx = idx_of(bound, cn->depth);
				FRG_ASSERT(height < ll);
				path[height++] = {cn, idx};
				n = cn->links[idx].load(std::memory_order_acquire);
			}

			// Backtrack to the deepest ancestor that has a sibling above the visited one.
			n = nullptr;
			while(height && !n) {
				auto &top = path[height - 1];
				for(unsigned int idx = top.idx + 1; idx < 16; idx++) {
					auto m = top.node->links[idx].load(std::memory_order_acquire);
					if(m) {
						top.idx = idx;
						n = m;
						break;
					}
				}
				if(!n)
					height--;
			}
			if(!n)
				return iterator{};

			// The sibling's subtree lies entirely above bound.
			bound = n->prefix;
		}
	}

private:
	Allocator _allocator;
	std::atomic<node *> _root;
};

} // namespace frg

#endif // FRG_RCU_RADIXTREE_HPP
