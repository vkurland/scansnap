/*
 * File names from a document's recognized text, using Apple's on-device
 * language model (src/namer.swift). Needs Apple Intelligence; nothing leaves
 * the Mac.
 */
#ifndef SCANSNAP_NAMER_H
#define SCANSNAP_NAMER_H

#include <stddef.h>

/* Describes the document from its recognized text. Each buffer holds n
 * bytes: name gets a file name without folder or extension
 * ("2026-11-14 PG&E Electric Bill"; the date is the document's own, or
 * today's when it has none), sender "PG&E" (empty when the text doesn't
 * say), kind "Electric Bill", keywords "PG&E, Electric Bill, 2026-11-14,
 * November 2026". 0 on success; -1 when there is too little text or the
 * model is unavailable or slow. Blocks for up to 20 s, usually about one. */
int doc_describe(const char *text, char *name, char *sender, char *kind, char *keywords, size_t n);

#endif
