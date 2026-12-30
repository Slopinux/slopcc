/*
 * Warnings (docs/slopcc/README.md §22, slopcc-002): correct C that is very likely a mistake.
 *
 * cc_warn() walks the functions of an analysed translation unit without errors. It only
 * reads the tree, so the output of the compiler is the same with and without it. By default
 * it finds
 *   - `if (x = 5)`: an assignment of a constant as a condition, without its own parentheses;
 *   - printf arguments that do not fit the format, and conversions that sloplibc's printf
 *     does not know;
 *   - a variable that is used although nothing can have set it;
 * and with WARN_ALL (-Wall) also
 *   - `if (x = y)`: any other assignment as a condition;
 *   - a function that can reach its end without returning its value.
 *
 * A warning that is wrong is worse than one that is missing, so what is not certain is left
 * out; the comments below say what that is.
 *
 * Recursion follows the tree, as in the analysis (sema.h).
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "sema.h"

#define WARN_MEMORY ((size_t)16 * 1024 * 1024) /* for the variables of one function */
#define WARN_SPARE ((size_t)1024 * 1024) /* left of the translation unit's memory */
#define REACH_ROUNDS 32                  /* see check_return() */

/*
 * A part of the function that is being walked. Two kinds are open at a time, innermost
 * first: loops, and regions. What stands in one region runs in order from its start, unless
 * it is left for good: each part that may be skipped has a region of its own, and a label,
 * where a jump may arrive, starts new ones.
 */
struct part {
    struct part *outer;
    unsigned id;
};

/* A local scalar variable declared without a value. */
struct wvar {
    struct wvar *next, *next_used;
    struct decl *decl;
    const struct node *read; /* the first use, if nothing before it sets the variable */
    unsigned loop;           /* the innermost loop at the declaration, 0: none */
    unsigned read_region;    /* the region, the statement and the number of that use, */
    unsigned read_stmt;
    unsigned read_no;
    unsigned read_loop;      /* and the outermost loop around it but not the declaration */
    unsigned char set;       /* something before may have set it: nothing to say */
};

struct warner {
    struct sema *s;
    unsigned flags;
    struct cc_arena arena;   /* the wvars of the function */
    int stop;                /* out of memory: no more warnings */
    int *brk, *cont;         /* set by a `break` or `continue` that runs */
    int skip;                /* the next block is the body of a switch: it starts at a label */
    struct wswitch *sw;
    struct part *regions, *loops;
    unsigned ids;
    unsigned stmt;           /* counts the full expressions */
    unsigned reads;          /* counts the uses of variables */
    unsigned dead;           /* inside code that never runs, as constant conditions tell */
    struct wvar *fresh;      /* the variables declared since the last named label */
    struct wvar *used, **used_tail; /* those with `read`, in order (next_used) */
    /* check_return() */
    struct decl *func;
    int again;               /* a goto to a label that was not known to be reached */
};

/* The innermost switch. */
struct wswitch {
    int known;               /* its value is the constant `value` */
    int matched;             /* and a case has it, so `default` is not an entry */
    struct cint value;
    /* check_return() */
    int live;                /* it is reached */
    int complete;            /* it has a default, or a case with that value */
};

static void warn(struct warner *w, const char *file, unsigned line, const char *fmt, ...)
{
    char msg[400];
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pp_warning_at(w->s->pp, file != NULL ? file : w->s->p->main_file, line,
                  (w->flags & WARN_ERROR) != 0, msg);
}

/* The value of an integer constant expression as a condition: 0 or 1, else -1. */
static int truth(const struct node *n)
{
    if (n->cst != CK_INT || n->cerr != CE_NONE)
        return -1;
    return !ci_zero_p(node_value(n));
}

/* The expression behind _Generic, and the function or object behind its conversion. */
static const struct node *plain(const struct node *n)
{
    while ((n->kind == N_GENERIC && n->c != NULL) || n->kind == N_CONV)
        n = n->kind == N_CONV ? n->a : n->c;
    return n;
}

/* The attribute `kind` of a function, from any of its declarations. */
static const struct attr *find_attr(const struct decl *d, int kind)
{
    const struct attr *a;

    for (; d != NULL; d = d->prior) {
        for (a = d->attrs; a != NULL; a = a->next) {
            if (a->kind == kind)
                return a;
        }
        for (a = d->attrs_after; a != NULL; a = a->next) {
            if (a->kind == kind)
                return a;
        }
    }
    return NULL;
}

/* The function a call names, or NULL (a call through a pointer). */
static const struct decl *callee(const struct node *call)
{
    const struct node *f = plain(call->a);

    return f->kind == N_IDENT && f->decl != NULL && f->decl->kind == D_FUNC ? f->decl : NULL;
}

/* ------------------------------------------------------------ formats */

/* One conversion specification of a printf format. */
struct spec {
    char text[24];           /* as written, for messages */
    int stars;               /* `*` as width and precision: int arguments before its own */
    char length;             /* h, l, j, z, t, 'H' for hh, 'L' for ll, or 0 */
    char conv;               /* the conversion character, 0 if printf does not know it */
};

static int one_of(uint32_t c, const char *set)
{
    return c != 0 && c < 128 && strchr(set, (int)c) != NULL;
}

/* Reads the specification after the '%' at *at of the n characters at u, and advances *at.
 * It knows what the printf of sloplibc does (parse_spec() in its printf.c), which fails
 * without printing anything for every other one: %n, %Lf, %ls and %5% among them. */
static void read_spec(const uint32_t *u, size_t n, size_t *at, struct spec *sp)
{
    size_t i = *at + 1, start = i, k, len = 0;
    int bare, known = 1;

    memset(sp, 0, sizeof *sp);
#define AT(k) ((k) < n ? u[k] : 0)
    while (one_of(AT(i), "-+ #0"))
        i++;
    if (AT(i) == '*') {
        sp->stars++;
        i++;
    } else {
        while (one_of(AT(i), "0123456789"))
            i++;
    }
    if (AT(i) == '.') {
        i++;
        if (AT(i) == '*') {
            sp->stars++;
            i++;
        } else {
            while (one_of(AT(i), "0123456789"))
                i++;
        }
    }
    if (one_of(AT(i), "hljzt")) {
        sp->length = (char)u[i++];
        if ((sp->length == 'h' || sp->length == 'l') && AT(i) == (uint32_t)sp->length) {
            sp->length = sp->length == 'h' ? 'H' : 'L';
            i++;
        }
    } else if (AT(i) == 'L') {
        known = 0;
        i++;
    }
    bare = i == start;
    if (!known)
        ;
    else if (one_of(AT(i), "diuoxX") ||
        (one_of(AT(i), "fFeEgGaA") && (sp->length == 0 || sp->length == 'l')) ||
        (one_of(AT(i), "csp") && sp->length == 0) || (AT(i) == '%' && bare))
        sp->conv = (char)AT(i);
    if (AT(i) != 0)
        i++;
#undef AT
    for (k = *at; k < i && len + 4 < sizeof sp->text; k++)
        sp->text[len++] = u[k] >= 0x20 && u[k] < 0x7f ? (char)u[k] : '?';
    if (k < i)
        memcpy(sp->text + len, "...", 3);
    *at = i;
}

/* What the specification wants, if `t`, the promoted type of its argument, is not that;
 * NULL if it fits. Only what printf would read wrongly is reported: neither the sign of an
 * integer nor `long` against `long long`, which have the same size. */
static const char *misfit(const struct spec *sp, const struct type *t)
{
    static const char *const names[][2] = {
        { "int", "unsigned int" }, { "long", "unsigned long" },
        { "long long", "unsigned long long" }
    };
    unsigned wide = sp->length == 'l' || sp->length == 'L' || sp->length == 'j' ||
                    sp->length == 'z' || sp->length == 't';

    switch (sp->conv) {
    case 's':
        if (is_pointer(t) && (is_char_kind(t->base->kind) || is_void(t->base)))
            return NULL;
        return "pointer to char";
    case 'p':
        return is_pointer(t) ? NULL : "pointer to void";
    case 'c':
        return is_integer(t) && kind_width(int_kind(t)) <= 32 ? NULL : "int";
    case 'd': case 'i': case 'u': case 'o': case 'x': case 'X':
        if (is_integer(t) && (wide ? kind_width(int_kind(t)) == 64
                                   : kind_width(int_kind(t)) <= 32))
            return NULL;
        if (sp->length == 'j')
            return "intmax_t";
        if (sp->length == 'z')
            return "size_t";
        if (sp->length == 't')
            return "ptrdiff_t";
        return names[sp->length == 'L' ? 2 : wide][sp->conv != 'd' && sp->conv != 'i'];
    default: /* a floating conversion */
        return t->kind == TY_DOUBLE ? NULL : "double";
    }
}

/* Checks the string literal `f` against the arguments from `arg` on, which is argument `no`
 * of the call; without `check` only the format itself (vprintf). The number of arguments
 * that it leaves over. */
static unsigned check_literal(struct warner *w, const struct node *f, const struct node *arg,
                          unsigned no, int check)
{
    const uint32_t *u = f->str->units;
    size_t n = f->str->count, i = 0;
    unsigned extra = 0;

    while (i < n && u[i] != 0) {
        struct spec sp;
        int k;

        if (u[i] != '%') {
            i++;
            continue;
        }
        read_spec(u, n, &i, &sp);
        if (sp.conv == 0) {
            warn(w, f->file, f->line, "printf does not know the format '%s': it fails and "
                 "prints nothing", sp.text);
            return 0;
        }
        for (k = 0; check && k < sp.stars + (sp.conv != '%'); k++) {
            const char *want;

            if (arg == NULL) {
                warn(w, f->file, f->line, "the format '%s' has no argument", sp.text);
                return 0;
            }
            if (k < sp.stars)
                want = is_integer(arg->ety) && kind_width(int_kind(arg->ety)) <= 32 ? NULL
                                                                                    : "int";
            else
                want = misfit(&sp, arg->ety);
            if (want != NULL)
                warn(w, arg->file, arg->line, "%s'%s' needs an argument of type '%s', but "
                     "argument %u has type '%s'", k < sp.stars ? "the '*' in " : "the format ",
                     sp.text, want, no, type_str(w->s, arg->ety));
            arg = arg->next;
            no++;
        }
    }
    for (; check && arg != NULL; arg = arg->next)
        extra++;
    return extra;
}

/* The same for a format that may be `x ? "one" : "other"`: what each of them leaves over. */
static unsigned check_format(struct warner *w, const struct node *f, const struct node *arg,
                             unsigned no, int check)
{
    unsigned a, b;

    f = plain(f);
    if (f->kind == N_STRING)
        return check_literal(w, f, arg, no, check);
    if (f->kind != N_COND)
        return 0;
    a = check_format(w, f->b, arg, no, check);
    b = check_format(w, f->c, arg, no, check);
    return a < b ? a : b;
}

/* A call of a function with __attribute__((format(printf, STRING, FIRST))). */
static void check_format_call(struct warner *w, const struct node *n)
{
    const struct decl *d = callee(n);
    const struct attr *a = d != NULL ? find_attr(d, A_FORMAT) : NULL;
    const struct node *arg = n->b, *f = NULL, *first = NULL;
    uint64_t string, from, i;
    unsigned extra;

    if (a == NULL || strcmp(a->arch->name, "printf") != 0)
        return;
    string = node_value(a->args).lo;
    from = node_value(a->args->next).lo;
    for (i = 1; arg != NULL; arg = arg->next, i++) {
        if (i == string)
            f = arg;
        if (i == from)
            first = arg;
    }
    if (f == NULL)
        return;
    extra = check_format(w, f, first, (unsigned)from, from != 0);
    if (extra != 0)
        warn(w, n->file, n->line, "the call has %u argument%s more than its format uses",
             extra, extra == 1 ? "" : "s");
}

/* ------------------------------------------------- variables without a value */

/*
 * A use of a variable is reported if the variable has no value there however the program
 * came to it. The walk goes through the function as it is written, so everything that can
 * set a variable before a use, in whatever branch, has been seen when the use comes; to take
 * its address counts as setting it. That leaves jumps backwards:
 *   - in a loop, what stands after the use may have run before it. It has not if it is in the
 *     same region: then the use came first, the first time round (`sum += a[i];`);
 *   - a label can be such a loop too, so it ends the search for the variables known there;
 *     and a jump from anywhere to a label in a loop gets to what stands before it there.
 * An expression has no fixed order, so a variable that is set beside its use there is left
 * out as well. Parameters, arrays, structures and volatile objects are not looked at.
 *
 * A use that never runs is not reported: behind a condition that a constant decides, and
 * behind a statement that is not left at its end, up to the next label of the same block. For
 * this the functions for statements return whether the statement never gets to its end; 0 also
 * if that is not certain.
 */

static void open_part(struct warner *w, struct part **list, struct part *p)
{
    p->outer = *list;
    p->id = ++w->ids;
    *list = p;
}

static void close_part(struct part **list)
{
    *list = (*list)->outer;
}

static int is_open(const struct part *p, unsigned id)
{
    while (p != NULL && p->id != id)
        p = p->outer;
    return p != NULL;
}

/* A place where a jump may arrive. */
static void new_regions(struct warner *w)
{
    struct part *p;

    for (p = w->regions; p != NULL; p = p->outer)
        p->id = ++w->ids;
}

static void track(struct warner *w, struct decl *d)
{
    struct wvar *v;

    if (!is_scalar(d->type) || (d->type->quals & (Q_VOLATILE | Q_ATOMIC)))
        return;
    v = cc_arena_alloc(&w->arena, sizeof *v);
    if (v == NULL) {
        w->stop = 1;
        return;
    }
    memset(v, 0, sizeof *v);
    v->decl = d;
    v->loop = w->loops != NULL ? w->loops->id : 0;
    v->next = w->fresh;
    w->fresh = v;
    d->warn = v;
}

static void use(struct warner *w, const struct node *n)
{
    struct wvar *v = n->decl != NULL ? n->decl->warn : NULL;
    const struct part *p;

    w->reads++;
    if (v == NULL || v->set || v->read != NULL || w->dead != 0)
        return;
    v->read = n;
    v->read_region = w->regions->id;
    v->read_stmt = w->stmt;
    v->read_no = w->reads;
    for (p = w->loops; p != NULL && p->id != v->loop; p = p->outer)
        v->read_loop = p->id;
    *w->used_tail = v;
    w->used_tail = &v->next_used;
}

/* The variable is set. `before` is the number of uses before the operands of what sets it:
 * the later ones are operands, so they come first (`x = x + 1`). */
static void set(struct warner *w, const struct decl *d, unsigned before)
{
    struct wvar *v = d != NULL ? d->warn : NULL;

    if (v == NULL || v->set)
        return;
    if (v->read == NULL || (v->read_stmt == w->stmt && v->read_no <= before) ||
        (v->read_loop != 0 && is_open(w->loops, v->read_loop) &&
         !is_open(w->regions, v->read_region)))
        v->set = 1;
}

/* A named label: nothing is known any more about the variables that were not used yet, and
 * about those whose use is in a loop around the label. */
static void named_label(struct warner *w)
{
    struct wvar *v;

    for (v = w->used; v != NULL; v = v->next_used) {
        if (v->read_loop != 0 && is_open(w->loops, v->read_loop))
            v->set = 1;
    }
    for (; w->fresh != NULL; w->fresh = w->fresh->next) {
        if (w->fresh->read == NULL)
            w->fresh->set = 1;
    }
}

static void walk(struct warner *w, const struct node *n);

/* An operand or branch that runs only sometimes, or never if `never`. */
static void walk_part(struct warner *w, const struct node *n, int never)
{
    struct part r;

    open_part(w, &w->regions, &r);
    w->dead += never != 0;
    walk(w, n);
    w->dead -= never != 0;
    close_part(&w->regions);
}

/* An lvalue that is assigned to, incremented (`reads`) or whose address is taken. */
static void walk_target(struct warner *w, const struct node *n, int reads, unsigned before)
{
    while (n->kind == N_GENERIC && n->c != NULL)
        n = n->c;
    if (n->kind != N_IDENT) {
        walk(w, n);
        return;
    }
    if (reads)
        use(w, n);
    set(w, n->decl, before);
}

static void walk_elems(struct warner *w, const struct decl *d)
{
    const struct init_elem *e;

    for (e = d->elems; e != NULL; e = e->next) {
        if (e->expr != NULL)
            walk(w, e->expr);
    }
}

static void walk(struct warner *w, const struct node *n)
{
    const struct node *i;
    unsigned before = w->reads;

    if (n == NULL || w->stop)
        return;
    switch (n->kind) {
    case N_IDENT:
        use(w, n);
        break;
    case N_GENERIC:
        walk(w, n->c);
        break;
    case N_CALL:
        check_format_call(w, n);
        walk(w, n->a);
        for (i = n->b; i != NULL; i = i->next)
            walk(w, i);
        break;
    case N_BUILTIN:
        for (i = n->a; i != NULL; i = i->next)
            walk(w, i);
        break;
    case N_INDEX: case N_COMMA:
        walk(w, n->a);
        walk(w, n->b);
        break;
    case N_MEMBER: case N_CONV:
        walk(w, n->a);
        break;
    case N_CAST:
        /* `(void)x;` says that x is not used */
        if (!is_void(n->type) || plain(n->a)->kind != N_IDENT)
            walk(w, n->a);
        break;
    case N_POSTINC: case N_POSTDEC:
        walk_target(w, n->a, 1, before);
        break;
    case N_UNARY:
        if (n->op == P_INC || n->op == P_DEC)
            walk_target(w, n->a, 1, before);
        else if (n->op == P_AMP)
            walk_target(w, n->a, 0, before);
        else
            walk(w, n->a);
        break;
    case N_BINARY:
        walk(w, n->a);
        if (n->op == P_ANDAND || n->op == P_OROR)
            walk_part(w, n->b, truth(n->a) == (n->op == P_OROR));
        else
            walk(w, n->b);
        break;
    case N_COND:
        walk(w, n->a);
        walk_part(w, n->b, truth(n->a) == 0);
        walk_part(w, n->c, truth(n->a) == 1);
        break;
    case N_ASSIGN:
        walk(w, n->b);
        walk_target(w, n->a, n->op != P_ASSIGN, before);
        break;
    case N_COMPOUND:
        if (n->decl != NULL)
            walk_elems(w, n->decl);
        break;
    default: /* constants, and operands that are not evaluated */
        break;
    }
}

/* A full expression. */
static void walk_full(struct warner *w, const struct node *n)
{
    w->stmt++;
    walk(w, n);
}

/* The controlling expression of if, while, do and for. */
static void walk_cond(struct warner *w, const struct node *n)
{
    if (n->kind == N_ASSIGN && n->op == P_ASSIGN && !n->paren &&
        (n->b->cst != CK_NONE || (w->flags & WARN_ALL)) && w->dead == 0)
        warn(w, n->file, n->line, "an assignment is used as a condition: write '==' to "
             "compare, or put it in parentheses");
    walk_full(w, n);
}

static int ends(const struct node *n);
static int walk_stmt(struct warner *w, const struct node *n);

/* Also returns 1 if the branch never runs. */
static int walk_branch(struct warner *w, const struct node *n, int never)
{
    struct part r;
    int over;

    open_part(w, &w->regions, &r);
    w->dead += never != 0;
    over = walk_stmt(w, n);
    w->dead -= never != 0;
    close_part(&w->regions);
    return never || over;
}

/* The body of a loop, or of a switch, where `continue` belongs to the loop around it. */
static int walk_body(struct warner *w, const struct node *n, int never, int *brk, int *cont)
{
    int *outer_brk = w->brk, *outer_cont = w->cont, over;

    w->brk = brk;
    w->cont = cont;
    over = walk_branch(w, n, never);
    w->brk = outer_brk;
    w->cont = outer_cont;
    return over;
}

static void open_switch(struct wswitch *sw, const struct node *n)
{
    memset(sw, 0, sizeof *sw);
    sw->known = truth(n->a) >= 0;
    sw->matched = n->matched;
    sw->value = node_value(n->a);
}

/* Whether a switch jumps to the label l, which is a case or default. */
static int is_entry(const struct wswitch *sw, const struct node *l)
{
    if (l->kind == N_DEFAULT)
        return !sw->matched;
    return !sw->known || ci_eq(node_value(l->a), sw->value);
}

/* Whether something can jump to one of the labels in front of a statement. */
static int is_target(const struct warner *w, const struct node *l)
{
    for (; l != NULL && (l->kind == N_LABEL || l->kind == N_CASE || l->kind == N_DEFAULT); l = l->d) {
        if (l->kind == N_LABEL || is_entry(w->sw, l))
            return 1;
    }
    return 0;
}

static int walk_block(struct warner *w, const struct node *n)
{
    const struct node *i;
    int over = w->skip;

    w->skip = 0;
    w->dead += (unsigned)over;
    for (i = n->a; i != NULL; i = i->next) {
        if (over && is_target(w, i)) {
            w->dead--;
            over = 0;
        }
        if (walk_stmt(w, i) && !over) {
            w->dead++;
            over = 1;
        }
    }
    w->dead -= (unsigned)over;
    return over;
}

static void walk_decls(struct warner *w, const struct node *n)
{
    struct decl *d;

    for (d = n->decl; d != NULL; d = d->next) {
        if (d->kind != D_VAR || d->duration != SD_AUTO)
            continue;
        if (d->init == NULL) {
            track(w, d);
        } else {
            w->stmt++;
            walk_elems(w, d);
        }
    }
}

static int walk_if(struct warner *w, const struct node *n)
{
    const struct node *arm;
    struct part r;
    int past = truth(n->a) == 1; /* a condition before is always true */
    int over;

    walk_cond(w, n->a);
    over = walk_branch(w, n->b, truth(n->a) == 0);
    for (arm = n->d; arm != NULL; arm = arm->next) {
        open_part(w, &w->regions, &r);
        w->dead += (unsigned)past;
        walk_cond(w, arm->a);
        over &= walk_branch(w, arm->b, truth(arm->a) == 0) | past;
        w->dead -= (unsigned)past;
        close_part(&w->regions);
        past |= truth(arm->a) == 1;
    }
    /* without an else, the end is reached if no condition is true */
    return (n->c != NULL ? walk_branch(w, n->c, past) : past) & over;
}

static int walk_loop(struct warner *w, const struct node *n)
{
    struct part loop, r;
    const struct node *cond = n->kind == N_FOR ? n->b : n->a;
    int brk = 0, cont = 0, over = 0;

    if (n->kind == N_FOR && n->a != NULL)
        walk_stmt(w, n->a);
    open_part(w, &w->loops, &loop);
    if (n->kind == N_FOR) {
        if (n->b != NULL)
            walk_cond(w, n->b);
        over = walk_body(w, n->d, n->b != NULL && truth(n->b) == 0, &brk, &cont) && !cont;
        /* `continue` skips the rest of the body, but not this */
        if (n->c != NULL) {
            w->stmt++;
            walk_part(w, n->c, over);
        }
        over = 0;
    } else if (n->kind == N_WHILE) {
        walk_cond(w, n->a);
        (void)walk_body(w, n->b, truth(n->a) == 0, &brk, &cont);
    } else {
        over = walk_body(w, n->b, 0, &brk, &cont) && !cont;
        open_part(w, &w->regions, &r);
        w->dead += (unsigned)over;
        walk_cond(w, n->a);
        w->dead -= (unsigned)over;
        close_part(&w->regions);
    }
    close_part(&w->loops);
    return !brk && (over || cond == NULL || truth(cond) == 1);
}

static int walk_switch(struct warner *w, const struct node *n)
{
    struct wswitch sw, *outer = w->sw;
    int brk = 0, over;

    walk_full(w, n->a);
    open_switch(&sw, n);
    w->sw = &sw;
    w->skip = n->b != NULL && n->b->kind == N_BLOCK;
    over = walk_body(w, n->b, 0, &brk, w->cont);
    w->sw = outer;
    return over && !brk && (n->has_default || sw.matched);
}

static int walk_stmt(struct warner *w, const struct node *n)
{
    const struct node *i;

    if (n == NULL || w->stop)
        return 0;
    switch (n->kind) {
    case N_BLOCK:
        return walk_block(w, n);
    case N_DECL:
        walk_decls(w, n);
        break;
    case N_EXPR:
        if (plain(n->a)->kind != N_IDENT) /* `x;` does nothing */
            walk_full(w, n->a);
        return ends(n->a);
    case N_IF:
        return walk_if(w, n);
    case N_SWITCH:
        return walk_switch(w, n);
    case N_CASE: case N_DEFAULT: case N_LABEL:
        for (i = n; i != NULL; i = i->d) {
            if (i->kind == N_LABEL)
                named_label(w);
        }
        new_regions(w);
        return walk_stmt(w, n->b);
    case N_WHILE: case N_DO: case N_FOR:
        return walk_loop(w, n);
    case N_RETURN:
        walk_full(w, n->a);
        return 1;
    case N_BREAK:
        if (w->dead == 0 && w->brk != NULL)
            *w->brk = 1;
        return 1;
    case N_CONTINUE:
        if (w->dead == 0 && w->cont != NULL)
            *w->cont = 1;
        return 1;
    case N_GOTO:
        return 1;
    case N_ASM:
        /* what the template does with its operands is not known: they count as set */
        w->stmt++;
        for (i = n->a; i != NULL; i = i->next)
            walk_target(w, i->a, 0, w->reads);
        for (i = n->c; i != NULL; i = i->next)
            walk_target(w, plain(i->a), 0, w->reads);
        break;
    default:
        break;
    }
    return 0;
}

/* ------------------------------------------------------- a missing return */

/* Where `break` and `continue` lead: whether one is reached. */
struct exits {
    int brk, cont;
};

/* Whether the evaluation of n never ends, because it calls a function that does not return. */
static int ends(const struct node *n)
{
    const struct node *i;
    const struct init_elem *e;
    const struct decl *d;
    int t;

    if (n == NULL)
        return 0;
    switch (n->kind) {
    case N_CALL:
        for (i = n->b; i != NULL; i = i->next) {
            if (ends(i))
                return 1;
        }
        d = callee(n);
        if (d == NULL)
            return ends(n->a);
        if (find_attr(d, A_NORETURN) != NULL)
            return 1;
        for (; d != NULL; d = d->prior) {
            if (d->is_noreturn)
                return 1;
        }
        return 0;
    case N_BUILTIN:
        if (n->builtin == B_UNREACHABLE || n->builtin == B_TRAP)
            return 1;
        for (i = n->a; i != NULL; i = i->next) {
            if (ends(i))
                return 1;
        }
        return 0;
    case N_GENERIC:
        return ends(n->c);
    case N_MEMBER: case N_CONV: case N_CAST: case N_POSTINC: case N_POSTDEC: case N_UNARY:
        return ends(n->a);
    case N_INDEX: case N_COMMA: case N_ASSIGN:
        return ends(n->a) || ends(n->b);
    case N_BINARY:
        if (n->op == P_ANDAND || n->op == P_OROR)
            return ends(n->a) || (truth(n->a) == (n->op == P_ANDAND) && ends(n->b));
        return ends(n->a) || ends(n->b);
    case N_COND:
        t = truth(n->a);
        return ends(n->a) || ((t == 0 || ends(n->b)) && (t == 1 || ends(n->c)));
    case N_COMPOUND:
        for (e = n->decl != NULL ? n->decl->elems : NULL; e != NULL; e = e->next) {
            if (ends(e->expr))
                return 1;
        }
        return 0;
    default:
        return 0;
    }
}

/* Whether the end of statement n is reached, if its start is (`live`). */
static int reach(struct warner *w, struct node *n, int live, struct exits *x);

static int reach_label(struct warner *w, struct node *n, int live)
{
    struct node *l;

    for (l = n; l != NULL; l = l->d) {
        if (l->kind == N_LABEL) {
            l->name->label = l;
            l->name->label_fn = w->func;
            live |= l->reached;
        } else if (w->sw != NULL) {
            int match = is_entry(w->sw, l);

            live |= w->sw->live && match;
            w->sw->complete |= match && (w->sw->known || l->kind == N_DEFAULT);
        }
    }
    return live;
}

static int reach_switch(struct warner *w, struct node *n, int live, struct exits *x)
{
    struct wswitch sw, *outer = w->sw;
    struct exits in = { 0, 0 };
    int out;

    open_switch(&sw, n);
    sw.live = live && !ends(n->a);
    w->sw = &sw;
    out = reach(w, n->b, 0, &in);
    w->sw = outer;
    x->cont |= in.cont;
    return out || in.brk || (sw.live && !sw.complete);
}

static int reach_loop(struct warner *w, struct node *n, int live)
{
    struct node *cond = n->kind == N_FOR ? n->b : n->a;
    struct exits in = { 0, 0 };
    int t = cond != NULL ? truth(cond) : 1, out;

    if (n->kind == N_FOR && n->a != NULL)
        live = n->a->kind == N_EXPR ? live && !ends(n->a->a) : reach(w, n->a, live, &in);
    if (n->kind != N_DO && cond != NULL && ends(cond))
        live = 0;
    out = reach(w, n->kind == N_FOR ? n->d : n->b, live && (n->kind == N_DO || t != 0), &in);
    out |= in.cont;
    if (n->kind != N_DO)
        out |= live; /* the condition is reached before the body, too */
    return in.brk || (out && t != 1 && (cond == NULL || !ends(cond)));
}

static int reach(struct warner *w, struct node *n, int live, struct exits *x)
{
    struct node *i;
    struct decl *d;
    const struct init_elem *e;
    int t, out;

    if (n == NULL)
        return live;
    switch (n->kind) {
    case N_BLOCK:
        for (i = n->a; i != NULL; i = i->next)
            live = reach(w, i, live, x);
        return live;
    case N_DECL:
        for (d = n->decl; d != NULL; d = d->next) {
            if (d->kind != D_VAR || d->duration != SD_AUTO)
                continue;
            for (e = d->elems; e != NULL; e = e->next)
                live = live && !ends(e->expr);
        }
        return live;
    case N_EXPR:
        return live && !ends(n->a);
    case N_IF:
        t = truth(n->a);
        live = live && !ends(n->a);
        out = reach(w, n->b, live && t != 0, x);
        live = live && t != 1;
        for (i = n->d; i != NULL; i = i->next) {
            t = truth(i->a);
            live = live && !ends(i->a);
            out |= reach(w, i->b, live && t != 0, x);
            live = live && t != 1;
        }
        return reach(w, n->c, live, x) || out;
    case N_SWITCH:
        return reach_switch(w, n, live, x);
    case N_CASE: case N_DEFAULT: case N_LABEL:
        return reach(w, n->b, reach_label(w, n, live), x);
    case N_WHILE: case N_DO: case N_FOR:
        return reach_loop(w, n, live);
    case N_GOTO:
        /* a label further down is known from the second round on */
        i = n->name->label_fn == w->func ? n->name->label : NULL;
        if (live && (i == NULL || !i->reached)) {
            w->again = 1;
            if (i != NULL)
                i->reached = 1;
        }
        return 0;
    case N_CONTINUE:
        x->cont |= live;
        return 0;
    case N_BREAK:
        x->brk |= live;
        return 0;
    case N_RETURN:
        return 0;
    default:
        return live;
    }
}

/* Whether the end of the function's body can be reached, as far as constant conditions and
 * functions that do not return tell. Each round finds the labels that a reached goto leads
 * to; a function that is not settled after REACH_ROUNDS is left out. */
static void check_return(struct warner *w, struct decl *d)
{
    const struct type *ret = (d->deftype != NULL ? d->deftype : d->type)->base;
    struct exits x = { 0, 0 };
    int round, out;

    if (is_void(ret) || find_attr(d, A_NORETURN) != NULL ||
        (d->linkage == L_EXTERNAL && strcmp(d->name->name, "main") == 0))
        return;
    for (round = 0; round < REACH_ROUNDS; round++) {
        w->again = 0;
        out = reach(w, d->body, 1, &x);
        if (!w->again) {
            if (out)
                warn(w, d->file, d->line, "'%s' can reach its end without a 'return', but "
                     "it returns '%s'", d->name->name, type_str(w->s, ret));
            return;
        }
    }
}

/* ----------------------------------------------------------- functions */

static void warn_function(struct warner *w, struct decl *d)
{
    struct part body;
    const struct wvar *v;

    cc_arena_init(&w->arena, WARN_MEMORY);
    w->func = d;
    w->regions = w->loops = NULL;
    w->fresh = w->used = NULL;
    w->used_tail = &w->used;
    open_part(w, &w->regions, &body);
    walk_stmt(w, d->body);
    for (v = w->used; v != NULL && !w->stop; v = v->next_used) {
        if (!v->set)
            warn(w, v->read->file, v->read->line, "'%s' is used here, but nothing has set it",
                 v->decl->name->name);
    }
    if ((w->flags & WARN_ALL) && !w->stop)
        check_return(w, d);
    cc_arena_release(&w->arena);
}

/* Warns about the translation unit analysed by cc_sema(). With WARN_ERROR each warning is
 * an error, which the caller finds in the count of errors. */
void cc_warn(struct sema *s, unsigned flags)
{
    struct warner w;
    struct node *n;

    memset(&w, 0, sizeof w);
    w.s = s;
    w.flags = flags;
    for (n = s->p->top; n != NULL && !w.stop && !sema_stopped(s); n = n->next) {
        /* the text of a type in a message takes memory that the compiler may need */
        if (s->pp->arena.limit - s->pp->arena.used < WARN_SPARE)
            return;
        if (n->kind == N_FUNCDEF && n->decl->body != NULL)
            warn_function(&w, n->decl);
    }
}
