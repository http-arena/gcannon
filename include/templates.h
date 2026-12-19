#pragma once

#include "options.h"
#include "worker.h"

/* The request templates, each with its pipeline of -p copies: --raw's files
   or --raw-dir's, their {RAND} and {SEQ} placeholders listed, or else a GET
   of the URL. With no URL the first file's Host header is the target, which
   goes into o. -1 on an error, which it has printed. */
int templates_build(options_t *o, request_tpl_t **out, int *num);

void templates_free(request_tpl_t *templates, int num);
