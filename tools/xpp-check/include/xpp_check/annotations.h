/*
 * Marks a function as an entry that lets its task migrate between threads.
 * xpp-check verifies every call to it. The first argument is the task; the
 * entry must copy or move that and every later argument into the task.
 */
#ifndef XPP_CHECK_ANNOTATIONS_H
#define XPP_CHECK_ANNOTATIONS_H

#if defined(__clang__)
#define XPP_CHECK_MIGRATABLE_ENTRY __attribute__((annotate("xpp::migratable_entry")))
#else
#define XPP_CHECK_MIGRATABLE_ENTRY
#endif

#endif // XPP_CHECK_ANNOTATIONS_H
