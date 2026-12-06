/* fstest: which staged Android files the root file system shows */
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
int main(void) {
	const char* p[] = {"/system/lib64/libandroid_runtime.so", "/system/lib64/libincfs.so",
					   "/system/lib64/libbinder.so", "/system/lib64/libz.so", "/system/lib64/libhwui.so",
					   "/system/lib64/libimg_utils.so", "/system/lib64/libinput.so", NULL};
	for (int i = 0; p[i]; i++) {
		struct stat st;
		int r = stat(p[i], &st);
		printf("[fstest] %s %s %lld\n", p[i], r == 0 ? "ok" : "MISSING", r == 0 ? (long long)st.st_size : 0LL);
	}
	DIR* d = opendir("/system/lib64");
	int n = 0;
	struct dirent* e;
	char last[64] = "";
	while (d && (e = readdir(d))) {
		n++;
		if (n >= 120 && n <= 125)
			printf("[fstest] entry %d %s\n", n, e->d_name);
		strncpy(last, e->d_name, 63);
	}
	printf("[fstest] /system/lib64: %d entries, last %s\n", n, last);
	return 0;
}
