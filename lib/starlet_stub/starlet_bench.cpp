// Stand-in for lib/starlet_bench.cpp when AURORA_STARLET_BENCH is off.
extern "C" void aurora_bench_frame() {}
extern "C" void aurora_bench_sim_tick() {}
extern "C" void aurora_bench_demo(int, unsigned) {}
