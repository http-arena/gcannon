#include "options.h"
#include "run.h"
#include "templates.h"

int main(int argc, char **argv)
{
    static options_t o;   /* large, and alive for the whole run */
    static run_t r;
    request_tpl_t *templates = NULL;
    int num_templates = 0;

    if (options_parse(&o, argc, argv) < 0 || options_target(&o) < 0 ||
        templates_build(&o, &templates, &num_templates) < 0 ||
        options_check_run(&o, num_templates) < 0) {
        templates_free(templates, num_templates);
        options_free(&o);
        return 1;
    }
    run_start(&r, &o, templates, num_templates);

    int rc = o.ramp.p99_us || o.sess_on ? run_steps(&r) : run_window(&r);
    if (rc < 0)
        rc = run_report(&r);
    run_free(&r);
    options_free(&o);
    return rc;
}
