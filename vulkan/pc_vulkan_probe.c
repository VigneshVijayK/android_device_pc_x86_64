/*
 * pc-vulkan-probe: exits 0 when a GPU has a Mesa Vulkan driver, 1 when none has. pc-drivers.sh runs it at
 * boot, keeps the Vulkan features when one has and takes them away when none has. It finds the GPU exactly as
 * vulkan.pc.so does (vulkan_gpu.h) and prints it: node, kernel driver and Vulkan driver, as in
 * "/dev/dri/renderD128 i915 vulkan.intel_hasvk.so".
 *
 * It used to create a Vulkan instance. At post-fs that hung on anv, NVK and Venus: the driver asks gralloc for
 * the allocator service, which is not running yet, the probe waited until its timeout, and every such PC lost
 * its Vulkan features (#378).
 *
 * "pc-vulkan-probe opt-in" prints instead the opt-in that GPU depends on (VULKAN_OPT_INS in vulkan_gpu.h:
 * "hasvk_gen7", "nvk_older"), on or off, and exits 0; it exits 1 when the GPU needs none. pc-drivers.sh keeps it in
 * vendor.pc.gpu.vulkan_opt_in for Settings.
 */
#include <stdio.h>
#include <string.h>

#include "vulkan_gpu.h"

static int print_opt_in(void)
{
	const char *opt_in = find_vulkan_opt_in();
	if (!opt_in)
		return 1;
	puts(opt_in);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "opt-in"))
		return print_opt_in();
	struct vulkan_gpu gpu;
	if (!find_vulkan_gpu(&gpu)) {
		puts("no GPU with a Vulkan driver");
		return 1;
	}
	printf("%s %s %s\n", gpu.node, gpu.kernel, gpu.driver);
	return 0;
}
