/*
 * /private/var made from its template (bsd/dev/board/core/var_template.c).
 */
#ifndef _SYS_BOARD_VAR_TEMPLATE_H_
#define _SYS_BOARD_VAR_TEMPLATE_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

/* who makes what a line asks for: 0, or an errno. One that is there already is no failure of a directory or a link. */
struct var_maker {
	int     (*directory)(const char *path, uint32_t mode, uint32_t uid, uint32_t gid);
	int     (*link)(const char *target, const char *path);
	int     (*file)(const char *path, const char *source, uint32_t mode, uint32_t uid, uint32_t gid);
};

struct var_made {
	uint32_t        directories, links, files, failed;
	int             error;          /* of the first line that failed ... */
	char            first[96];      /* ... and its path, cut to this */
};

__BEGIN_DECLS
/* Every line of TEXT, which is cut up; one that fails does not stop the ones after it. */
void darwin_var_make(char *text, const struct var_maker *maker, struct var_made *made);
__END_DECLS

#endif /* _SYS_BOARD_VAR_TEMPLATE_H_ */
