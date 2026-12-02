set(incs .)
set(srcs ap_main.c)

# The factory AP image only calls bk_init(); the CP owns the NAND agent, FTL
# and USB MSC (dropped in this image), so no extra components are needed.
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}")
