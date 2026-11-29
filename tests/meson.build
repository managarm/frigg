gtest = dependency('gtest_main')

test_executable = executable('frigg_tests',
	'dyn_bitset.cpp',
	'eternal.cpp',
	'function_ref.cpp',
	'rcu_btree.cpp',
	'rcu_radixtree.cpp',
	'safe_int.cpp',
	'seqlock.cpp',
	'sharded_slab.cpp',
	'size_overflow.cpp',
	'slab.cpp',
	'support.cpp',
	'tests.cpp',
	dependencies: [
		gtest, frigg_dep
	],
	override_options: ['cpp_std=c++23'],
	native: true,
	install: false
)

test('frigg tests', test_executable)
