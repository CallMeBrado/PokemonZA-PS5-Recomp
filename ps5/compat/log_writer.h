#ifndef POKOPIA_LOG_WRITER_H
#define POKOPIA_LOG_WRITER_H

#include <stdio.h>

int pokopia_log_flush(FILE *stream);
void pokopia_log_start(FILE *log);  /* from now on this log is written by its own thread */
void pokopia_log_stop_delay(void);  /* the game is stopping: write now, and directly from here on */
void pokopia_log_settle(void);      /* signal handler: give the writer time for the last lines */

#endif
