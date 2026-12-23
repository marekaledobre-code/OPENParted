/* Regression: a missing filesystem name must not be passed to %s. */
#include "../src/device.c"

int
main(void)
{
	PmPartition part = {0}, *out = NULL;
	PmPartition child = { .kind = PM_KIND_LABEL, .id = "vnd0a" };
	char err[256] = "";

	part.children = &child;
	part.child_count = 1;
	if (find_part(&part, 1, "a", &out) || out != &child ||
	    !find_part(&part, 1, "b", &out) || !find_part(&part, 1, "sd0a", &out))
		return 1;
	part.children = NULL;
	part.child_count = 0;
	if (verify_ext_super(NULL, &part, NULL, 0, err, sizeof err) != -1)
		return 1;
	if (strstr(err, "weryfikacji ext") == NULL)
		return 1;
	puts("DEVICE_NULL_FS PASS");
	return 0;
}
