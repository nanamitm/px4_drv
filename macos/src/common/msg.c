// msg.c - POSIX logging implementation (replaces Windows msg.c)

#include "msg.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static pthread_mutex_t msg_lock = PTHREAD_MUTEX_INITIALIZER;
static enum msg_mode mode = MSG_MODE_NONE;
static FILE *log_file = NULL;

void msg_set_mode(enum msg_mode new_mode)
{
	pthread_mutex_lock(&msg_lock);
	mode = new_mode;
	pthread_mutex_unlock(&msg_lock);
}

enum msg_mode msg_get_mode(void)
{
	return mode;
}

bool msg_open_file(const wchar_t *path)
{
	char buf[1024];
	int i;
	bool ok;

	if (!path)
		return false;

	/* Convert wchar_t path to narrow string (ASCII paths only) */
	for (i = 0; i < 1023 && path[i]; i++)
		buf[i] = (char)path[i];
	buf[i] = '\0';

	pthread_mutex_lock(&msg_lock);
	if (log_file) {
		fclose(log_file);
		log_file = NULL;
	}
	log_file = fopen(buf, "a");
	ok = (log_file != NULL);
	pthread_mutex_unlock(&msg_lock);
	return ok;
}

void msg_close_file(void)
{
	pthread_mutex_lock(&msg_lock);
	if (log_file) {
		fclose(log_file);
		log_file = NULL;
	}
	pthread_mutex_unlock(&msg_lock);
}

int msg_printf(const char *format, ...)
{
	va_list args;
	char buf[1024];
	int c;

	pthread_mutex_lock(&msg_lock);
	if (mode == MSG_MODE_NONE) {
		pthread_mutex_unlock(&msg_lock);
		return 0;
	}

	va_start(args, format);
	c = vsnprintf(buf, sizeof(buf), format, args);
	va_end(args);

	if (c >= 0) {
		if (mode & MSG_MODE_CONSOLE)
			fputs(buf, stderr);

		if ((mode & MSG_MODE_LOG_FILE) && log_file)
			fputs(buf, log_file);
	} else {
		c = 0;
	}
	pthread_mutex_unlock(&msg_lock);

	return c;
}
