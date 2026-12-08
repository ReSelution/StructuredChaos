# Catch2 Dependency. Its own self-tests are a quarter of all objects and are
# not ours to run.
catch2_dep = dependency(
  'catch2-with-main',
  fallback: ['catch2', 'catch2_with_main_dep'],
  default_options: ['tests=false'],
)

# UBSan only prints by default, which would leave a failing run green.
test_env = environment()
test_env.set('UBSAN_OPTIONS', 'halt_on_error=1:print_stacktrace=1')

# Instrumented binaries are several times slower, and unoptimized ones leave
# little headroom for the contended threading tests on a small CI runner.
if sc_asan or sc_tsan
  test_timeout = 300
elif get_option('optimization') == '0'
  test_timeout = 120
else
  test_timeout = 30
endif

# The ECS, see src/sc/ecs.
test_ecs = executable(
  'test_ecs',
  sources: [
    'ecs/test_extract.cpp',
    'ecs/test_inherit.cpp',
    'ecs/test_prefab.cpp',
    'ecs/test_resource.cpp',
    'ecs/test_runtime.cpp',
    'ecs/test_save.cpp',
    'ecs/test_relation.cpp',
    'ecs/test_scheduler.cpp',
    'ecs/test_world.cpp',
  ],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('ECS Tests', test_ecs, env: test_env, timeout: test_timeout)

# Not a test: run by hand, see the file. In the ASan build, where it finds something.
if sc_asan and meson.get_compiler('cpp').has_argument('-fsanitize=fuzzer-no-link')
  executable(
    'fuzz_save',
    sources: ['ecs/fuzz_save.cpp'],
    cpp_args: ['-fsanitize=fuzzer-no-link'],
    link_args: ['-fsanitize=fuzzer'],
    dependencies: [sc_dep],
  )
endif

# What must not compile, which no test in a program can say. Takes the flags from
# compile_commands.json: a cross build has others, and tests the same rules natively.
if not meson.is_cross_build()
  test(
    'ECS Compile Failures',
    find_program('python3'),
    args: [files('compile_fail/run.py'), meson.project_build_root()],
    timeout: 600,
  )
endif

# Not tests: run under perf stat by hand, see the files.
executable(
  'perf_ecs_commands',
  sources: ['ecs/perf_commands.cpp'],
  dependencies: [sc_dep],
)
executable(
  'perf_ecs_save',
  sources: ['ecs/perf_save.cpp'],
  dependencies: [sc_dep],
)
executable(
  'perf_ecs_world',
  sources: ['ecs/perf_world.cpp'],
  dependencies: [sc_dep],
)

test_threading = executable(
  'test_threading',
  sources: [
    'threading/test_background.cpp',
    'threading/test_ring_queue.cpp',
    'threading/test_future_group.cpp',
    'threading/test_threading.cpp',
  ],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('threading Tests', test_threading, env: test_env, timeout: test_timeout)

test_hash = executable(
  'test_hash',
  sources: [
    'hash/test_hash.cpp',
  ],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('Hash Tests', test_hash, env: test_env, timeout: test_timeout)

test_logger = executable(
  'test_logger',
  sources: [
    'logger/test_logger.cpp',
  ],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('Logger Tests', test_logger, env: test_env, timeout: test_timeout)

test_stats = executable(
  'test_stats',
  sources: [
    'stats/test_stats.cpp',
  ],
  # Tells the test what was configured, so it can check that the option
  # actually reaches the code.
  cpp_args: ['-DSC_TEST_EXPECT_STATS=' + get_option('enable_chaos_stats').to_int().to_string()],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('Stats Tests', test_stats, env: test_env, timeout: test_timeout)

test_magpie = executable(
  'test_magpie',
  sources: [
    'localizations/bench_magpie.cpp',
    'localizations/test_magpie.cpp',
  ],
  # Tells the test what was configured, so it can check that the option
  # actually reaches the code.
  cpp_args: ['-DSC_TEST_EXPECT_DUMP=' + get_option('dump_magpie').to_int().to_string()],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('Magpie Tests', test_magpie, env: test_env, timeout: test_timeout)
benchmark(
  'Magpie Benchmarks',
  test_magpie,
  args: ['[!benchmark]'],
  timeout: 300,
)

test_io = executable(
  'test_io',
  sources: [
    'io/test_atomic_file.cpp',
    'io/test_codec.cpp',
    'io/test_file_reader.cpp',
  ],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('IO Tests', test_io, env: test_env, timeout: test_timeout)

test_memory = executable(
  'test_memory',
  sources: [
    'memory/bench_heap.cpp',
    'memory/test_arena_pool.cpp',
    'memory/test_deferred.cpp',
    'memory/test_heap.cpp',
    'memory/test_huge_page_resource.cpp',
    'memory/test_monotonic_resource.cpp',
    'memory/test_range_cache.cpp',
    'memory/test_virtual_memory.cpp',
  ],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('Memory Tests', test_memory, env: test_env, timeout: test_timeout)
benchmark(
  'Memory Benchmarks',
  test_memory,
  args: ['[!benchmark]'],
  timeout: 300,
)

test_util = executable(
  'test_util',
  sources: [
    'util/test_fixed_string.cpp',
  ],
  dependencies: [
    catch2_dep,
    sc_dep,
  ],
)

test('Util Tests', test_util, env: test_env, timeout: test_timeout)

# The other ECS libraries are only fetched and built for this.
if get_option('ecs_comparison')
  subdir('ecs_compare')
endif
