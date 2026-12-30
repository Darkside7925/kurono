// the job queue
#ifndef KP_JOBS_H
#define KP_JOBS_H
#include "kp.h"
#define JS_PENDING 3
#define JS_HELD 4
#define JS_PROCESSING 5
#define JS_CANCELED 7
#define JS_ABORTED 8
#define JS_COMPLETED 9
#define MAX_JOBS 64

typedef struct {
    int id, state, in_fmt, pages, remote_id, attempts;
    char printer[128], user[64], title[192], message[256];
    opts_t opt;
    long long created, done, retry_at;     // unix seconds
    pid_t child;
    int test;                              // a test page
} job_t;

extern job_t g_jobs[MAX_JOBS];
extern int g_njobs, g_next_id;
extern int g_status_dirty;

job_t *job_find(int id);
job_t *job_new(const char *printer, const char *title, const char *user);
void job_data_path(int id, char *out, size_t n);
void job_save(job_t *j);
void jobs_load(void);
void job_submit(job_t *j);                 // data file is in place
int  job_cancel(job_t *j);
void jobs_tick(void);
void job_child_exit(pid_t pid, int status);
int  jobs_active(void);
const char *state_word(int s);
const char *reason_words(const char *reasons, char *out, size_t n);
#endif
