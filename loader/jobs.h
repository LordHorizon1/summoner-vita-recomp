/* Work shared between processor cores. jobs_run calls fn(ctx, part) for every part 0..parts-1, some of
 * them on other cores, and returns when all are done. The calling core works too, so it never waits for
 * a helper that has not started. Between jobs_begin and jobs_end the helpers stand ready; outside they sleep. */
#pragma once
#include <stdint.h>
void jobs_start(void);
void jobs_begin(void);
void jobs_end(void);
void jobs_run(void (*fn)(const void *ctx, int part), const void *ctx, int parts);
void jobs_report(unsigned frames);
