#define _POSIX_C_SOURCE 200809L

/* Config file and configtest.
 * from the reference: ../lifesaver-references/rsnapshot/rsnapshot-program.pl
 *   - find_config_file()/parse_cmd_line_opts() lines 407-508: default config
 *     file and -c override
 *   - parse_config_file() lines 518-625: comment/blank handling, tabs required
 *     between fields, ERROR file/line reporting, include_conf
 *   - validate_config_file() lines 1535-1635 and exit_configtest() lines
 *     2738-2754: mandatory config_version/job checks and "Syntax OK" output
 *   - rsnapshot.conf.default.in: comment format and tab-separated directives
 * my inference: job directive fields/options for lifesaver (source,
 * destination, exclude/exclude_from, archive/encrypt/encrypt_key, keep/strategy,
 * bwlimit) and optional named block form. */

#include "config.h"
#include "ssh.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    if(!err || errlen == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static void cfg_error(const char *path, int line, const char *fmt, ...)
{
    va_list ap;
    if(line > 0)
        fprintf(stderr, "ERROR: %s on line %d: ", path, line);
    else
        fprintf(stderr, "ERROR: %s: ", path);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static char *xstrdup(const char *s)
{
    size_t len = strlen(s);
    char *out = malloc(len + 1);
    if(out)
        memcpy(out, s, len + 1);
    return out;
}

static int add_string(char ***arr, size_t *count, const char *s)
{
    char **na = realloc(*arr, (*count + 1) * sizeof(*na));
    if(!na)
        return -1;
    na[*count] = xstrdup(s);
    if(!na[*count])
        return -1;
    *arr = na;
    (*count)++;
    return 0;
}

static void job_free(struct job *j)
{
    free(j->name);
    free(j->source);
    free(j->destination);
    for(size_t i = 0; i < j->exclude_count; i++)
        free(j->excludes[i]);
    free(j->excludes);
    for(size_t i = 0; i < j->exclude_from_count; i++)
        free(j->exclude_from[i]);
    free(j->exclude_from);
    for(size_t i = 0; i < j->encrypt_key_count; i++)
        free(j->encrypt_keys[i]);
    free(j->encrypt_keys);
    free(j->strategy);
    free(j->bwlimit);
    memset(j, 0, sizeof(*j));
}

void config_free(struct config *cfg)
{
    if(!cfg)
        return;
    for(size_t i = 0; i < cfg->job_count; i++)
        job_free(&cfg->jobs[i]);
    free(cfg->jobs);
    free(cfg->path);
    memset(cfg, 0, sizeof(*cfg));
}

static int valid_job_name(const char *name)
{
    if(!name || !*name)
        return 0;
    for(const char *p = name; *p; p++)
        if(!isalnum((unsigned char)*p) && *p != '_' && *p != '-')
            return 0;
    return 1;
}

static int has_traversal(const char *path)
{
    const char *p = path;
    while(*p) {
        while(*p == '/')
            p++;
        const char *start = p;
        while(*p && *p != '/')
            p++;
        size_t len = (size_t)(p - start);
        if(len == 2 && start[0] == '.' && start[1] == '.')
            return 1;
    }
    return 0;
}

static int validate_strategy_str(const char *strategy)
{
    if(!strategy || !*strategy)
        return -1;
    char *copy = xstrdup(strategy);
    if(!copy)
        return -1;
    int ok = -1;
    size_t count = 0;
    char *save = NULL;
    for(char *tok = strtok_r(copy, " \t", &save); tok;
        tok = strtok_r(NULL, " \t", &save)) {
        char *colon = strchr(tok, ':');
        if(!colon || strchr(colon + 1, ':') || colon == tok ||
           colon[1] == '\0') {
            ok = -1;
            break;
        }
        int good = 1;
        for(const char *p = tok; p < colon; p++)
            if(!isdigit((unsigned char)*p))
                good = 0;
        for(const char *p = colon + 1; *p; p++)
            if(!isdigit((unsigned char)*p))
                good = 0;
        if(!good) {
            ok = -1;
            break;
        }
        count++;
        ok = 0;
    }
    free(copy);
    if(count == 0)
        return -1;
    return ok;
}

static int parse_bool(const char *s, int *out)
{
    if(!s || !*s) {
        *out = 1;
        return 0;
    }
    if(strcmp(s, "1") == 0 || strcmp(s, "true") == 0 ||
       strcmp(s, "yes") == 0 || strcmp(s, "on") == 0) {
        *out = 1;
        return 0;
    }
    if(strcmp(s, "0") == 0 || strcmp(s, "false") == 0 ||
       strcmp(s, "no") == 0 || strcmp(s, "off") == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int set_string_field(char **dst, const char *val)
{
    char *copy = xstrdup(val);
    if(!copy)
        return -1;
    free(*dst);
    *dst = copy;
    return 0;
}

static int apply_option(struct job *j, const char *key, const char *val,
                        const char *path, int line)
{
    if(strcmp(key, "source") == 0) {
        if(!val || !*val) {
            cfg_error(path, line, "empty source path");
            return -1;
        }
        if(set_string_field(&j->source, val) != 0)
            return -1;
        return 0;
    }
    if(strcmp(key, "destination") == 0) {
        if(!val || !*val) {
            cfg_error(path, line, "empty destination path");
            return -1;
        }
        if(set_string_field(&j->destination, val) != 0)
            return -1;
        return 0;
    }
    if(strcmp(key, "exclude") == 0) {
        if(!val || !*val) {
            cfg_error(path, line, "empty exclude pattern");
            return -1;
        }
        if(add_string(&j->excludes, &j->exclude_count, val) != 0) {
            cfg_error(path, line, "out of memory");
            return -1;
        }
        return 0;
    }
    if(strcmp(key, "exclude_from") == 0) {
        if(!val || !*val) {
            cfg_error(path, line, "empty exclude_from path");
            return -1;
        }
        if(add_string(&j->exclude_from, &j->exclude_from_count, val) != 0) {
            cfg_error(path, line, "out of memory");
            return -1;
        }
        return 0;
    }
    if(strcmp(key, "encrypt_key") == 0 || strcmp(key, "encrypt-to") == 0) {
        if(!val || !*val) {
            cfg_error(path, line, "empty encrypt_key");
            return -1;
        }
        if(add_string(&j->encrypt_keys, &j->encrypt_key_count, val) != 0) {
            cfg_error(path, line, "out of memory");
            return -1;
        }
        return 0;
    }
    if(strcmp(key, "archive") == 0) {
        int b = 1;
        if(parse_bool(val, &b) != 0) {
            cfg_error(path, line, "invalid archive value: %s", val);
            return -1;
        }
        j->archive = b;
        return 0;
    }
    if(strcmp(key, "encrypt") == 0) {
        int b = 1;
        if(parse_bool(val, &b) != 0) {
            cfg_error(path, line, "invalid encrypt value: %s", val);
            return -1;
        }
        j->encrypt = b;
        return 0;
    }
    if(strcmp(key, "keep") == 0) {
        if(!val || !*val) {
            cfg_error(path, line, "empty keep value");
            return -1;
        }
        for(const char *p = val; *p; p++) {
            if(!isdigit((unsigned char)*p)) {
                cfg_error(path, line, "keep must be a positive number: %s",
                          val);
                return -1;
            }
        }
        unsigned long v = strtoul(val, NULL, 10);
        if(v < 1) {
            cfg_error(path, line, "keep must be at least 1: %s", val);
            return -1;
        }
        j->keep = v;
        j->has_keep = 1;
        return 0;
    }
    if(strcmp(key, "strategy") == 0) {
        if(validate_strategy_str(val) != 0) {
            cfg_error(path, line, "invalid retention strategy: %s",
                      val ? val : "");
            return -1;
        }
        if(set_string_field(&j->strategy, val) != 0)
            return -1;
        return 0;
    }
    if(strcmp(key, "bwlimit") == 0) {
        if(!val || !*val || strpbrk(val, " \t") != NULL) {
            cfg_error(path, line, "invalid bwlimit value: %s",
                      val ? val : "");
            return -1;
        }
        if(set_string_field(&j->bwlimit, val) != 0)
            return -1;
        return 0;
    }
    cfg_error(path, line, "unknown job option: %s", key);
    return -1;
}

static struct job *new_job(struct config *cfg)
{
    struct job *nj = realloc(cfg->jobs, (cfg->job_count + 1) * sizeof(*nj));
    if(!nj)
        return NULL;
    cfg->jobs = nj;
    struct job *j = &cfg->jobs[cfg->job_count++];
    memset(j, 0, sizeof(*j));
    return j;
}

static int parse_inline_options(struct config *cfg, struct job *j,
                                char **tokens, int ntokens, int start,
                                const char *path, int line)
{
    for(int i = start; i < ntokens; i++) {
        char *tok = tokens[i];
        char *eq = strchr(tok, '=');
        if(eq) {
            *eq = '\0';
            const char *key = tok;
            const char *val = eq + 1;
            if(apply_option(j, key, val, path, line) != 0)
                return -1;
        }
        else if(strcmp(tok, "archive") == 0) {
            j->archive = 1;
        }
        else if(strcmp(tok, "encrypt") == 0) {
            j->encrypt = 1;
        }
        else if(!j->source) {
            if(set_string_field(&j->source, tok) != 0)
                return -1;
        }
        else if(!j->destination) {
            if(set_string_field(&j->destination, tok) != 0)
                return -1;
        }
        else {
            cfg_error(path, line, "unexpected field in job line: %s", tok);
            return -1;
        }
    }
    (void)cfg;
    return 0;
}

static int split_tabs(char *line, char **tokens, int max_tokens)
{
    int n = 0;
    char *p = line;
    while(*p) {
        char *tab = strchr(p, '\t');
        if(tab)
            *tab = '\0';
        char *s = p;
        while(*s && isspace((unsigned char)*s))
            s++;
        char *e = s + strlen(s);
        while(e > s && isspace((unsigned char)e[-1]))
            *--e = '\0';
        if(*s && n < max_tokens)
            tokens[n++] = s;
        if(!tab)
            break;
        p = tab + 1;
    }
    return n;
}

int config_load(const char *path, struct config *cfg,
                char *err, size_t errlen)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->path = xstrdup(path);
    if(!cfg->path) {
        set_err(err, errlen, "out of memory");
        return -1;
    }

    FILE *fp = fopen(path, "r");
    if(!fp) {
        fprintf(stderr,
                "Config file \"%s\" does not exist or is not readable.\n",
                path);
        set_err(err, errlen, "cannot read config file: %s", path);
        config_free(cfg);
        return -1;
    }

    int errors = 0;
    char *version = NULL;
    int version_line = 0;
    char **global_excludes = NULL;
    size_t global_exclude_count = 0;
    char **global_exclude_from = NULL;
    size_t global_exclude_from_count = 0;
    int cur = -1;

    char *line = NULL;
    size_t linecap = 0;
    ssize_t got;
    int lineno = 0;
    while((got = getline(&line, &linecap, fp)) >= 0) {
        lineno++;
        while(got > 0 && (line[got - 1] == '\n' || line[got - 1] == '\r'))
            line[--got] = '\0';
        char *p = line;
        while(*p && isspace((unsigned char)*p))
            p++;
        if(!*p || *p == '#')
            continue;
        char *end = p + strlen(p);
        while(end > p && isspace((unsigned char)end[-1]))
            *--end = '\0';

        if(!strchr(p, '\t') && strpbrk(p, " \t") != NULL) {
            cfg_error(path, lineno,
                      "%s - missing tabs to separate words - change spaces to tabs.",
                      p);
            errors++;
            continue;
        }

        char *tokens[130];
        int ntokens = split_tabs(p, tokens, 128);
        if(ntokens == 0)
            continue;
        const char *var = tokens[0];

        if(strcmp(var, "config_version") == 0) {
            if(ntokens < 2) {
                cfg_error(path, lineno, "config_version has no value");
                errors++;
            }
            else {
                free(version);
                version = xstrdup(tokens[1]);
                version_line = lineno;
            }
        }
        else if(strcmp(var, "job") == 0 || strcmp(var, "backup") == 0) {
            if(ntokens < 2) {
                cfg_error(path, lineno, "%s - no job name specified", p);
                errors++;
                cur = -1;
                continue;
            }
            struct job *j = new_job(cfg);
            if(!j) {
                cfg_error(path, lineno, "out of memory");
                errors++;
                cur = -1;
                continue;
            }
            j->line = lineno;
            j->name = xstrdup(tokens[1]);
            if(!j->name) {
                cfg_error(path, lineno, "out of memory");
                errors++;
                cur = -1;
                continue;
            }
            if(ntokens == 2) {
                cur = (int)cfg->job_count - 1;
            }
            else {
                cur = -1;
                if(parse_inline_options(cfg, j, tokens, ntokens, 2,
                                        path, lineno) != 0)
                    errors++;
            }
        }
        else if(strcmp(var, "exclude") == 0 ||
                strcmp(var, "exclude_from") == 0) {
            if(ntokens < 2) {
                cfg_error(path, lineno, "%s has no value", var);
                errors++;
                continue;
            }
            if(cur >= 0) {
                if(apply_option(&cfg->jobs[cur], var, tokens[1],
                                path, lineno) != 0)
                    errors++;
            }
            else {
                int rc;
                if(strcmp(var, "exclude") == 0)
                    rc = add_string(&global_excludes,
                                    &global_exclude_count, tokens[1]);
                else
                    rc = add_string(&global_exclude_from,
                                    &global_exclude_from_count, tokens[1]);
                if(rc != 0) {
                    cfg_error(path, lineno, "out of memory");
                    errors++;
                }
            }
        }
        else if(strcmp(var, "end") == 0 || strcmp(var, "endjob") == 0) {
            cur = -1;
        }
        else if(cur >= 0 &&
                (strcmp(var, "source") == 0 ||
                 strcmp(var, "destination") == 0 ||
                 strcmp(var, "encrypt_key") == 0 ||
                 strcmp(var, "keep") == 0 ||
                 strcmp(var, "strategy") == 0 ||
                 strcmp(var, "bwlimit") == 0)) {
            if(ntokens < 2) {
                cfg_error(path, lineno, "%s has no value", var);
                errors++;
            }
            else if(ntokens > 2) {
                cfg_error(path, lineno, "%s has too many fields", var);
                errors++;
            }
            else if(apply_option(&cfg->jobs[cur], var, tokens[1],
                                 path, lineno) != 0)
                errors++;
        }
        else if(cur >= 0 && (strcmp(var, "archive") == 0 ||
                             strcmp(var, "encrypt") == 0)) {
            const char *val = ntokens >= 2 ? tokens[1] : NULL;
            if(ntokens > 2) {
                cfg_error(path, lineno, "%s has too many fields", var);
                errors++;
            }
            else if(apply_option(&cfg->jobs[cur], var, val,
                                 path, lineno) != 0)
                errors++;
        }
        else {
            cfg_error(path, lineno, "unknown directive: %s", var);
            errors++;
        }
    }
    free(line);
    fclose(fp);

    if(!version) {
        cfg_error(path, 0,
                  "config_version was not defined. lifesaver can not continue.");
        errors++;
    }
    else if(strcmp(version, "1") != 0 && strcmp(version, "1.0") != 0 &&
            strcmp(version, "1.2") != 0) {
        cfg_error(path, version_line, "config_version not recognized!");
        errors++;
    }
    free(version);

    /* Apply global excludes to every job. */
    for(size_t i = 0; i < cfg->job_count; i++) {
        struct job *j = &cfg->jobs[i];
        for(size_t k = 0; k < global_exclude_count; k++)
            add_string(&j->excludes, &j->exclude_count,
                       global_excludes[k]);
        for(size_t k = 0; k < global_exclude_from_count; k++)
            add_string(&j->exclude_from, &j->exclude_from_count,
                       global_exclude_from[k]);
    }
    for(size_t i = 0; i < global_exclude_count; i++)
        free(global_excludes[i]);
    free(global_excludes);
    for(size_t i = 0; i < global_exclude_from_count; i++)
        free(global_exclude_from[i]);
    free(global_exclude_from);

    if(cfg->job_count == 0) {
        cfg_error(path, 0,
                  "At least one backup job must be set. "
                  "lifesaver can not continue.");
        errors++;
    }

    for(size_t i = 0; i < cfg->job_count; i++) {
        struct job *j = &cfg->jobs[i];
        if(!valid_job_name(j->name)) {
            cfg_error(path, j->line,
                      "invalid job name: %s", j->name ? j->name : "");
            errors++;
        }
        for(size_t k = 0; k < i; k++) {
            if(cfg->jobs[k].name && j->name &&
               strcmp(cfg->jobs[k].name, j->name) == 0) {
                cfg_error(path, j->line, "duplicate job name: %s", j->name);
                errors++;
                break;
            }
        }
        if(!j->source || !*j->source) {
            cfg_error(path, j->line,
                      "job \"%s\": no source path specified",
                      j->name ? j->name : "?");
            errors++;
        }
        else if(has_traversal(j->source)) {
            cfg_error(path, j->line,
                      "job \"%s\": directory traversal in source %s",
                      j->name ? j->name : "?", j->source);
            errors++;
        }
        if(!j->destination || !*j->destination) {
            cfg_error(path, j->line,
                      "job \"%s\": no destination path specified",
                      j->name ? j->name : "?");
            errors++;
        }
        else {
            struct dest d;
            char derr[256];
            if(dest_parse(j->destination, &d, derr, sizeof(derr)) != 0) {
                cfg_error(path, j->line,
                          "job \"%s\": invalid destination %s: %s",
                          j->name ? j->name : "?", j->destination, derr);
                errors++;
            }
            else
                dest_free(&d);
        }
        if((j->encrypt || j->encrypt_key_count > 0) && !j->archive) {
            cfg_error(path, j->line,
                      "job \"%s\": encryption requires archive bag",
                      j->name ? j->name : "?");
            errors++;
        }
        for(size_t k = 0; k < j->exclude_count; k++)
            if(!j->excludes[k] || !*j->excludes[k]) {
                cfg_error(path, j->line,
                          "job \"%s\": empty exclude pattern",
                          j->name ? j->name : "?");
                errors++;
            }
        for(size_t k = 0; k < j->exclude_from_count; k++)
            if(!j->exclude_from[k] || !*j->exclude_from[k]) {
                cfg_error(path, j->line,
                          "job \"%s\": empty exclude_from path",
                          j->name ? j->name : "?");
                errors++;
            }
    }

    if(errors > 0) {
        fprintf(stderr,
                "Errors were found in %s, lifesaver can not continue. "
                "If you think an entry looks right, make sure you don't "
                "have spaces where only tabs should be.\n", path);
        set_err(err, errlen, "config file contains errors");
        return -1;
    }
    return 0;
}
