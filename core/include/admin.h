#pragma once

/* Handle admin API requests on the metrics port.
 * auth_header: value of the Authorization header (may be NULL).
 * Routes:
 *   POST /admin/drain/{container_id}    — set container to DRAINING
 *   POST /admin/scale/out               — force a scale-out event
 *   POST /admin/scale/in                — force a scale-in event
 *   PUT  /admin/config/threshold        — update scale threshold live
 *   GET  /admin/routes                  — list current route table
 *   POST /admin/routes                  — add a route
 *   PUT  /admin/routes                  — update a route
 *   DELETE /admin/routes                — remove a route
 *
 * Returns 1 if the path was handled, 0 if not an admin path. */
int admin_handle(int fd, const char *method, const char *path,
                 const char *body, const char *auth_header);

/* Set the admin auth token. Called from main.c during init. */
void admin_set_token(const char *token);
