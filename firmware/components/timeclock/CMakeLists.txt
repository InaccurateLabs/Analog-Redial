idf_component_register(
    SRCS "timeclock.c" "clk_sched.c"
    INCLUDE_DIRS "include"
    REQUIRES audio player weather
)
