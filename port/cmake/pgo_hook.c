/* task 6.33, PORT_PGO=gen only: write the .gcda files at the end of a run.
 * Two things stop gcov's own exit-time dump here: the process is ended by the shutdown watchdog / libctru without running it (no file appeared on
 * the emulated SD card), and a dump started in a stage with a 10 s watchdog (C3D_Fini) is cut, because ~210 files take longer than that.
 * Stage 5 of plat_shutdown ("link: result files", watchdog 90 s) announces itself through plat_log, which calls fputs(buf, stdout):
 * the linker wrap of fputs dumps the profile when it sees that line. Needs a run that ends through plat_shutdown (test mode with exit_at=TICK). */
#include <stdio.h>
#include <string.h>
extern int __real_fputs(const char *s, FILE *f);
extern void __gcov_dump(void);

int __wrap_fputs(const char *s, FILE *f)
{
    static int done;
    if (!done && f == stdout && !strncmp(s, "shutdown: 5 link", 16)) {
        done = 1;
        __gcov_dump();
    }
    return __real_fputs(s, f);
}
