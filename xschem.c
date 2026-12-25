/*----------------------------------------------------------------------*/
/* xschem.c --- Read schematics and symbols from xschem			*/
/*									*/
/* An xschem symbol becomes an object in the user library.  Its "format" */
/* attribute, which is the pattern for the SPICE netlist, becomes a	*/
/* "spice:" info label, and the attributes in its "template" become the	*/
/* parameters of the object.  A schematic becomes a page.  Symbols that	*/
/* have a schematic of their own are linked to another page.		*/
/*									*/
/* Finding files and evaluating Tcl attributes is done by the procedures */
/* in the file "xschem.tcl".						*/
/*									*/
/* SPDX-License-Identifier: Apache-2.0					*/
/*----------------------------------------------------------------------*/

#if defined(TCL_WRAPPER) && !defined(HAVE_PYTHON)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

#include <tk.h>

#ifndef _MSC_VER
#include <X11/Intrinsic.h>
#include <X11/StringDefs.h>
#endif

#include "xcircuit.h"
#include "colordefs.h"
#include "prototypes.h"

extern Tcl_Interp *xcinterp;
extern XCWindowData *areawin;
extern Globaldata xobjs;
extern fontinfo *fonts;
extern short fontcount;

/* The grid of 10 units in xschem becomes 16 units in xcircuit.  Text	*/
/* is scaled to be about the same width.				*/

#define XS_SCALE 1.6
#define XS_TEXT 1.75
#define XS_LIMIT 30000		/* Largest coordinate to use on a page */

#define PIN_LAYER 5		/* Boxes on this layer are pins */

/*----------------------------------------------------------------------*/
/* Contents of a file							*/
/*----------------------------------------------------------------------*/

/* Attributes, given as "name=value" */

typedef struct _attrib {
    char *key;
    char *value;
    struct _attrib *next;
} attrib;

/* One line, box, wire, symbol instance, etc. */

typedef struct {
    char type;			/* Letter at the start of the record	*/
    int layer;
    int number;			/* Number of values in "v"		*/
    double *v;			/* Coordinates				*/
    int rot, flip;
    char *text;			/* Text, or the name of a symbol	*/
    attrib *attr;
    struct _xsfile *embedded;	/* Symbol that is defined in place	*/
} record;

typedef struct _xsfile {
    record *rec;
    int number;
    char *global;		/* Attributes of a symbol		*/
    char *spice;		/* Text to add to a SPICE netlist	*/
    Boolean has_version;
} xsfile;

/* A pin of a symbol */

typedef struct {
    char *name;
    double x, y;
    int order;
    Boolean ignore;
} sympin;

/* A symbol, as used in one or more schematics */

enum symclass {SYM_DEVICE, SYM_LABEL, SYM_PORT, SYM_NOCONN, SYM_COMMANDS,
	SYM_TAP, SYM_IGNORE, SYM_MISSING};

typedef struct _xssymbol {
    char *key;			/* File name and alternate schematic	*/
    int class;
    char name[80];		/* Name of the subcircuit		*/
    objectptr obj;		/* Or NULL if there is nothing to draw	*/
    attrib *global;
    attrib *templ;
    char *format;
    char *schematic;		/* File name, or NULL			*/
    char *definition;		/* Text defining the subcircuit		*/
    sympin *pin;
    int npins;
    char prefix;		/* First letter of the device name	*/
    Boolean probe;		/* Only shows simulation results	*/
    Boolean netlisted;
    Boolean loaded;		/* Its schematic has been read		*/
    struct _xssymbol *next;
} xssymbol;

/* Symbols already read are kept, so that schematics which are read one	*/
/* after another share the same symbols.				*/

static xssymbol *symbols = NULL;

/* Things that were left out, for a summary at the end */

static int num_graphs, num_missing, num_shorted, num_pages;

/* Forward declaration */

static xssymbol *get_symbol(char *, char *, attrib *, xsfile *);

/* There is no Tcl version of calloc() to go with Tcl's free() */

static void *xs_calloc(int number, int size)
{
    void *new = (void *)malloc(number * size);

    memset(new, 0, number * size);
    return new;
}

/*----------------------------------------------------------------------*/
/* Attributes								*/
/*----------------------------------------------------------------------*/

static char *get_attrib(attrib *list, char *key)
{
    for (; list != NULL; list = list->next)
	if (!strcmp(list->key, key)) return list->value;
    return NULL;
}

static Boolean attrib_is(attrib *list, char *key, char *value)
{
    char *found = get_attrib(list, key);

    return (found != NULL && !strcmp(found, value)) ? TRUE : FALSE;
}

static void free_attribs(attrib *list)
{
    attrib *next;

    for (; list != NULL; list = next) {
	next = list->next;
	free(list->key);
	free(list->value);
	free(list);
    }
}

static Boolean is_space(char c)
{
    return (isspace(c) || c == ';') ? TRUE : FALSE;
}

/* Separate a string into attributes.  Values containing spaces are in	*/
/* quotes.  A backslash makes the next character part of the value.	*/

static attrib *parse_attribs(char *text)
{
    attrib *list = NULL, **last = &list, *new;
    char *key, *value, *out;
    Boolean quoted;

    if (text == NULL) return NULL;

    while (1) {
	while (is_space(*text)) text++;
	if (*text == '\0') break;

	key = out = strdup(text);
	while (*text != '\0' && *text != '=' && !is_space(*text)) {
	    if (*text != '"' && *text != '\\') *out++ = *text;
	    text++;
	}
	*out = '\0';
	while (is_space(*text)) text++;
	if (*text != '=') {
	    free(key);		/* No value */
	    continue;
	}
	text++;
	while (is_space(*text)) text++;

	value = out = strdup(text);
	for (quoted = FALSE; *text != '\0'; text++) {
	    if (*text == '\\' && *(text + 1) != '\0')
		*out++ = *++text;
	    else if (*text == '"')
		quoted = !quoted;
	    else if (!quoted && is_space(*text))
		break;
	    else
		*out++ = *text;
	}
	*out = '\0';

	if (get_attrib(list, key) != NULL) {	/* Only the first one counts */
	    free(key);
	    free(value);
	    continue;
	}
	new = (attrib *)malloc(sizeof(attrib));
	new->key = key;
	new->value = value;
	new->next = NULL;
	*last = new;
	last = &new->next;
    }
    return list;
}

/*----------------------------------------------------------------------*/
/* Calls to procedures in xschem.tcl.  Returns an allocated string, or	*/
/* NULL if there was an error or the result is an empty string.		*/
/*----------------------------------------------------------------------*/

static char *call_tcl(char *proc, char *arg1, char *arg2)
{
    Tcl_Obj *objv[3];
    char *result = NULL;
    int i, objc = 0;

    objv[objc++] = Tcl_NewStringObj(proc, -1);
    if (arg1 != NULL) objv[objc++] = Tcl_NewStringObj(arg1, -1);
    if (arg2 != NULL) objv[objc++] = Tcl_NewStringObj(arg2, -1);
    for (i = 0; i < objc; i++) Tcl_IncrRefCount(objv[i]);

    if (Tcl_EvalObjv(xcinterp, objc, objv, TCL_EVAL_GLOBAL) != TCL_OK)
	Fprintf(stderr, "Error:  %s\n", Tcl_GetStringResult(xcinterp));
    else if (*Tcl_GetStringResult(xcinterp) != '\0')
	result = strdup(Tcl_GetStringResult(xcinterp));

    for (i = 0; i < objc; i++) Tcl_DecrRefCount(objv[i]);
    Tcl_ResetResult(xcinterp);
    return result;
}

/* Return a copy of an attribute value, after evaluating any Tcl */

static char *evaluate(char *text)
{
    char *result;

    if (text == NULL) return NULL;
    if (strncmp(text, "tcleval(", 8)) return strdup(text);
    result = call_tcl("xcircuit::xschem::evaluate", text, NULL);
    return (result == NULL) ? strdup("") : result;
}

/*----------------------------------------------------------------------*/
/* Read a file								*/
/*----------------------------------------------------------------------*/

/* Get a string in braces, and move "pos" to the end of it */

static char *read_braces(char **pos)
{
    char *text = *pos, *string, *out;
    int depth = 0;

    while (isspace(*text)) text++;
    if (*text != '{') return strdup("");
    string = out = (char *)malloc(strlen(text) + 1);
    for (; *text != '\0'; text++) {
	if (*text == '\\' && *(text + 1) != '\0')
	    *out++ = *++text;
	else if (*text == '{') {
	    if (depth++ > 0) *out++ = '{';
	}
	else if (*text == '}') {
	    if (--depth == 0) {
		text++;
		break;
	    }
	    *out++ = '}';
	}
	else
	    *out++ = *text;
    }
    *out = '\0';
    *pos = text;
    return (char *)realloc(string, strlen(string) + 1);
}

static double read_number(char **pos)
{
    char *end;
    double value = strtod(*pos, &end);

    *pos = end;
    return value;
}

static void read_values(record *rec, char **pos, int number)
{
    int i;

    rec->number = number;
    rec->v = (double *)malloc(max(1, number) * sizeof(double));
    for (i = 0; i < number; i++) rec->v[i] = read_number(pos);
}

static void free_file(xsfile *file)
{
    int i;

    for (i = 0; i < file->number; i++) {
	if (file->rec[i].v != NULL) free(file->rec[i].v);
	if (file->rec[i].text != NULL) free(file->rec[i].text);
	free_attribs(file->rec[i].attr);
	if (file->rec[i].embedded != NULL) free_file(file->rec[i].embedded);
    }
    if (file->rec != NULL) free(file->rec);
    if (file->global != NULL) free(file->global);
    if (file->spice != NULL) free(file->spice);
    free(file);
}

/* Read records up to the end of the string, or the end of an embedded	*/
/* symbol.								*/

static xsfile *read_records(char **pos)
{
    xsfile *file = (xsfile *)xs_calloc(1, sizeof(xsfile));
    record *rec, newrec;
    char *text = *pos, *string, type;
    Boolean keep;
    int n;

    while (*text != '\0') {
	while (isspace(*text)) text++;
	if (*text == '\0') break;
	type = *text++;
	if (type == ']') break;

	memset(&newrec, 0, sizeof(record));
	newrec.type = type;
	keep = TRUE;

	switch (type) {
	    case 'K': case 'G': case 'S': case 'V': case 'E': case 'F': case 'v':
		string = read_braces(&text);
		if (type == 'v') file->has_version = TRUE;
		/* Older files have the symbol attributes in 'G' */
		if ((type == 'K' || (type == 'G' && file->global == NULL)) &&
			strspn(string, " \t\n") < strlen(string)) {
		    if (file->global != NULL) free(file->global);
		    file->global = string;
		}
		else if (type == 'S' && file->spice == NULL)
		    file->spice = string;
		else
		    free(string);
		keep = FALSE;
		break;
	    case 'L': case 'B':
		newrec.layer = (int)read_number(&text);
		read_values(&newrec, &text, 4);
		break;
	    case 'P':
		newrec.layer = (int)read_number(&text);
		n = (int)read_number(&text);
		read_values(&newrec, &text, 2 * max(0, n));
		break;
	    case 'A':
		newrec.layer = (int)read_number(&text);
		read_values(&newrec, &text, 5);
		break;
	    case 'N':
		read_values(&newrec, &text, 4);
		break;
	    case 'T':
		newrec.text = read_braces(&text);
		read_values(&newrec, &text, 6);
		newrec.rot = (int)newrec.v[2];
		newrec.flip = (int)newrec.v[3];
		break;
	    case 'C':
		newrec.text = read_braces(&text);
		read_values(&newrec, &text, 4);
		newrec.rot = (int)newrec.v[2];
		newrec.flip = (int)newrec.v[3];
		break;
	    case '[':
		if (file->number > 0 && file->rec[file->number - 1].type == 'C' &&
				file->rec[file->number - 1].embedded == NULL)
		    file->rec[file->number - 1].embedded = read_records(&text);
		else
		    free_file(read_records(&text));
		keep = FALSE;
		break;
	    default:
		while (*text != '\0' && *text != '\n') text++;
		keep = FALSE;
		break;
	}
	if (!keep) continue;

	string = read_braces(&text);
	newrec.attr = parse_attribs(string);
	free(string);

	if (file->number % 64 == 0)
	    file->rec = (record *)realloc(file->rec, (file->number + 64) *
			sizeof(record));
	rec = file->rec + file->number++;
	*rec = newrec;
    }
    *pos = text;
    return file;
}

/* Returns NULL if this is not an xschem file */

static xsfile *read_file(char *filename)
{
    FILE *fp;
    xsfile *file = NULL;
    char *text, *pos;
    long size;

    if ((fp = fopen(filename, "r")) == NULL) return NULL;
    fseek(fp, 0L, SEEK_END);
    size = ftell(fp);
    rewind(fp);
    if (size > 0) {
	text = (char *)malloc(size + 1);
	size = fread(text, 1, size, fp);
	text[size] = '\0';
	for (pos = text; isspace(*pos); pos++);
	file = read_records(&pos);
	free(text);

	/* The version is usually, but not always, at the start of the file */

	if (file->number == 0 && file->global == NULL && !file->has_version) {
	    free_file(file);
	    file = NULL;
	}
    }
    fclose(fp);
    return file;
}

/*----------------------------------------------------------------------*/
/* Create labels							*/
/*----------------------------------------------------------------------*/

static short to_xc(double value)
{
    return (short)lround(value * XS_SCALE);
}

/* Add a part to the end of a string.  Any text is copied. */

static void add_part(stringpart **head, int type, char *text)
{
    stringpart *part = (stringpart *)malloc(sizeof(stringpart));

    part->type = type;
    part->nextpart = NULL;
    part->data.string = (text == NULL) ? NULL : strdup(text);
    while (*head != NULL) head = &((*head)->nextpart);
    *head = part;
}

/* Add text which may have more than one line.  For an info label, a	*/
/* percent sign is an escape character, so it must be doubled.		*/

static void add_text(stringpart **head, char *text, Boolean info)
{
    char *buffer = (char *)malloc(2 * strlen(text) + 1), *out = buffer;

    for (; ; text++) {
	if (*text == '\n' || *text == '\0') {
	    *out = '\0';
	    if (out > buffer) add_part(head, TEXT_STRING, buffer);
	    if (*text == '\0') break;
	    add_part(head, RETURN, NULL);
	    out = buffer;
	}
	else if (*text == '\t')
	    *out++ = ' ';
	else if (*text != '\r') {
	    if (*text == '%' && info) *out++ = '%';
	    *out++ = *text;
	}
    }
    free(buffer);
}

static labelptr xs_label(objectptr obj, u_char pin, int x, int y, int anchor,
	double scale)
{
    labelptr *newlab;

    NEW_LABEL(newlab, obj);
    labeldefaults(*newlab, pin, x, y);
    (*newlab)->anchor = anchor;
    (*newlab)->scale = scale;
    if (pin == NORMAL) (*newlab)->color = DEFAULTCOLOR;
    return *newlab;
}

static void set_font(labelptr lab, char *family)
{
    int i;

    for (i = 0; i < fontcount; i++)
	if (!strcmp(fonts[i].family, family)) break;
    if (i == fontcount) {
	if (loadfontfile(family) < 0) return;
	for (i = 0; i < fontcount; i++)
	    if (!strcmp(fonts[i].family, family)) break;
	if (i == fontcount) return;
    }
    lab->string->data.font = i;
}

/* Find how to anchor text which xschem draws from the top left corner,	*/
/* and then flips and rotates.  Text that is drawn vertically is always	*/
/* read from the bottom to the top.  Returns the angle.			*/

static float place_text(record *rec, int *anchor)
{
    int x = rec->flip ? -1 : 1, y = 1, tmp, i, along, up;

    /* Direction from the origin to the center of the text, where "y"	*/
    /* goes down							*/

    for (i = 0; i < (rec->rot & 3); i++) {
	tmp = x;
	x = -y;
	y = tmp;
    }
    along = (rec->rot & 1) ? -y : x;
    up = (rec->rot & 1) ? -x : -y;

    *anchor = FLIPINV;
    if (attrib_is(rec->attr, "hcenter", "true")) *anchor |= NOTLEFT;
    else if (along < 0) *anchor |= NOTLEFT | RIGHT;
    if (attrib_is(rec->attr, "vcenter", "true")) *anchor |= NOTBOTTOM;
    else if (up < 0) *anchor |= NOTBOTTOM | TOP;
    return (rec->rot & 1) ? 270.0 : 0.0;
}

/*----------------------------------------------------------------------*/
/* Parameters								*/
/*----------------------------------------------------------------------*/

/* The two parts of a device name:  The first letter, and the rest	*/

#define KEY_CLASS "class"
#define KEY_INDEX "index"

/* Name of the parameter for an attribute, or NULL if it isn't one */

static char *param_key(char *key)
{
    if (!strcmp(key, "name")) return NULL;
    if (!strcmp(key, KEY_CLASS)) return "xschem_class";
    if (!strcmp(key, KEY_INDEX)) return "xschem_index";
    return key;
}

/* Make a string which can be used as the value of a parameter */

static stringpart *param_string(char *value)
{
    stringpart *string = NULL;

    add_text(&string, value, FALSE);
    if (string == NULL) add_part(&string, TEXT_STRING, "");
    add_part(&string, PARAM_END, NULL);
    return string;
}

/* Make a Tcl expression from a value which refers to other parameters.	*/
/* The names of parameters must be separated from what comes after.	*/

/* "@" may also be the start of the name of a value in ngspice, such as	*/
/* "@m.xm1.m0[gm]" or "@r1[i]", which is not a parameter.		*/

static Boolean is_param_name(char *text)
{
    if (*text++ != '@') return FALSE;
    while (isalnum(*text) || *text == '_') text++;
    return (*text != '.' && *text != '[') ? TRUE : FALSE;
}

static char *param_expr(char *value)
{
    char *expr = (char *)malloc(2 * strlen(value) + 32), *out;

    strcpy(expr, "xcircuit::xsexpr {");
    out = expr + strlen(expr);
    while (*value != '\0') {
	if (is_param_name(value)) {
	    *out++ = *value++;
	    while (isalnum(*value) || *value == '_') *out++ = *value++;
	    if (*value != '\0' && !isspace(*value)) *out++ = ' ';
	}
	else
	    *out++ = *value++;
    }
    strcpy(out, "}");
    return expr;
}

static Boolean is_expression(char *value)
{
    if (strstr(value, "expr(") != NULL) return TRUE;
    for (; (value = strchr(value, '@')) != NULL; value++)
	if (is_param_name(value)) return TRUE;
    return FALSE;
}

/* Create a parameter with the value of an attribute.  If "is_expr" is	*/
/* TRUE then make an expression, whether it is needed or not.		*/

static oparamptr new_param(char *key, char *value, Boolean is_expr)
{
    oparamptr ops = make_new_parameter(key);
    char *text;

    /* Tcl which refers to other parameters has to be evaluated later */

    text = (strchr(value, '@') != NULL) ? strdup(value) : evaluate(value);

    ops->next = NULL;
    if (is_expr || is_expression(text)) {
	ops->type = XC_EXPR;
	ops->which = P_SUBSTRING;
	ops->parameter.expr = param_expr(text);
    }
    else {
	ops->type = XC_STRING;
	ops->which = P_SUBSTRING;
	ops->parameter.string = param_string(text);
    }
    free(text);
    return ops;
}

/* Add a parameter to an object, unless it already has it */

static void add_param(objectptr obj, char *key, char *value)
{
    oparamptr *last;

    for (last = &obj->params; *last != NULL; last = &(*last)->next)
	if (!strcmp((*last)->key, key)) return;
    *last = new_param(key, value, FALSE);
}

static void add_inst_param(objinstptr inst, char *key, char *value)
{
    oparamptr ops, def = match_param(inst->thisobject, key);

    if (def == NULL) return;
    if (def->type == XC_STRING && !is_expression(value) &&
		!textcomp(def->parameter.string, value, NULL)) return;

    /* An expression can only be replaced by another expression */
    ops = new_param(key, value, (def->type == XC_EXPR) ? TRUE : FALSE);
    ops->next = inst->params;
    inst->params = ops;
}

/* Add an existing parameter to a string */

static void add_param_ref(stringpart **head, char *key)
{
    add_part(head, PARAM_START, key);
}

/*----------------------------------------------------------------------*/
/* Convert a "format" attribute, or the text that is displayed on a	*/
/* symbol, into a string.  Words that start with "@" are replaced:	*/
/*									*/
/*   @name			Name of the device			*/
/*   @pinlist			All pins				*/
/*   @@<name> or @#<number>	One pin					*/
/*   @symname			Name of the symbol			*/
/*   @<attribute>		Parameter				*/
/*									*/
/* The word ends at a space, another "@", or a backslash.  "info" is	*/
/* TRUE for netlist information, which is the only place where the name	*/
/* of a net can be used.						*/
/*----------------------------------------------------------------------*/

/* Add the name of a pin.  In an info label, it ends at a space, so if	*/
/* something else comes "next" then it must be in quotes.		*/

static void add_pin(stringpart **head, xssymbol *sym, int n, char *next)
{
    char **name, *text;
    int i, number;

    if (sym->pin[n].ignore) return;
    name = expandbundle(sym->pin[n].name, &number);
    for (i = 0; i < number; i++) {
	text = (char *)malloc(strlen(name[i]) + 8);
	if (i == number - 1 && *next != '\0' && !isspace(*next))
	    sprintf(text, "%%p\"%s\"", name[i]);
	else
	    sprintf(text, "%s%%p%s", (i > 0) ? " " : "", name[i]);
	add_part(head, TEXT_STRING, text);
	free(text);
    }
    freebundle(name, number);
}

static void add_format(stringpart **head, char *text, xssymbol *sym, Boolean info)
{
    char *buffer = (char *)malloc(strlen(text) + 1), *out = buffer;
    char *word, *end, *key, *value, save;
    int i, j;
    Boolean first;

    while (*text != '\0') {
	if (*text == '\\') {
	    if (*(++text) != '\0') {
		if (*text != '\n') *out++ = *text;
		text++;
	    }
	    continue;
	}
	if ((*text != '@' && *text != '%') || (*text == '%' &&
			!isalpha(*(text + 1)) && *(text + 1) != '_')) {
	    *out++ = *text++;
	    continue;
	}

	/* Get the word */

	save = *text;
	for (end = text + 1; *end == '@'; end++);
	if (!strncmp(end, "tcleval(", 8) && (key = strrchr(end, ')')) != NULL)
	    end = key + 1;
	while (*end != '\0' && !is_space(*end) && *end != '@' && *end != '%' &&
			*end != '\\') end++;
	word = strdup(text);
	word[end - text] = '\0';
	text = end;
	if (*text == '\\' && *(text + 1) != '\n') text++;

	*out = '\0';
	if (*buffer != '\0') add_text(head, buffer, info);
	out = buffer;
	*buffer = '\0';

	key = word + 1;
	if (!strcmp(key, "name")) {
	    add_param_ref(head, KEY_CLASS);
	    add_param_ref(head, KEY_INDEX);
	}
	else if (!strcmp(key, "symname"))
	    add_text(head, sym->name, info);
	else if (!strncmp(key, "tcleval(", 8)) {
	    value = evaluate(key);
	    add_text(head, value, info);
	    free(value);
	}
	else if (!strcmp(key, "pinlist")) {
	    if (info) {
		first = TRUE;
		for (i = 0; i < sym->npins; i++) {
		    for (j = 0; j < i; j++)
			if (!strcmp(sym->pin[i].name, sym->pin[j].name)) break;
		    if (j < i || sym->pin[i].ignore) continue;
		    if (!first) add_part(head, TEXT_STRING, " ");
		    first = FALSE;
		    add_pin(head, sym, i, (i == sym->npins - 1) ? text : " ");
		}
	    }
	}
	else if (*key == '@' || *key == '#') {
	    if ((value = strchr(key, ':')) != NULL) *value++ = '\0';
	    if (info && (value == NULL || !strcmp(value, "net_name"))) {
		for (i = 0; i < sym->npins; i++)
		    if (!strcmp(sym->pin[i].name, key + 1)) break;
		if (i == sym->npins && *key == '#') i = atoi(key + 1);
		if (i >= 0 && i < sym->npins) add_pin(head, sym, i, text);
	    }
	}
	else {
	    /* Anything after the name which can't be part of it is text */

	    value = strdup(key);
	    i = strlen(key);
	    while (match_param(sym->obj, param_key(key)) == NULL && i > 1 &&
			!isalnum(key[i - 1]) && key[i - 1] != '_')
		key[--i] = '\0';
	    if (match_param(sym->obj, param_key(key)) != NULL) {
		add_param_ref(head, param_key(key));
		if (value[i] != '\0') add_text(head, value + i, info);
	    }
	    else if (save == '%')
		add_text(head, value, info);
	    free(value);
	}
	free(word);
    }
    *out = '\0';
    if (*buffer != '\0') add_text(head, buffer, info);
    free(buffer);
}

/* Do the same with plain text, using the values of one instance */

static char *substitute(char *text, xssymbol *sym, attrib *attr)
{
    char *result = strdup(""), *key, *end, *value;
    int len = 0, n;

    while (*text != '\0') {
	value = NULL;
	if (*text == '\\' && *(text + 1) != '\0') text++;
	else if (*text == '@') {
	    for (end = text + 1; isalnum(*end) || *end == '_'; end++);
	    if (end > text + 1) {
		key = strdup(text + 1);
		key[end - text - 1] = '\0';
		value = get_attrib(attr, key);
		if (value == NULL) value = get_attrib(sym->templ, key);
		if (value == NULL && !strcmp(key, "symname")) value = sym->name;
		if (value == NULL && !strcmp(key, "schname"))
		    value = "tcleval([file rootname [file tail [xschem get schname]]])";
		value = (value == NULL) ? strdup("") : evaluate(value);
		free(key);
		text = end;
		if (*text == '\\') text++;
	    }
	}
	n = (value == NULL) ? 1 : strlen(value);
	result = (char *)realloc(result, len + n + 1);
	if (value != NULL) {
	    strcpy(result + len, value);
	    free(value);
	}
	else
	    result[len] = *text++;
	len += n;
	result[len] = '\0';
    }
    value = evaluate(result);
    free(result);
    return value;
}

/*----------------------------------------------------------------------*/
/* Drawing								*/
/*----------------------------------------------------------------------*/

/* Create a polygon.  On a schematic page, an open polygon is a wire	*/
/* unless it is part of a path, so use a path for any other lines.	*/

static void xs_polygon(objectptr obj, XPoint *points, int number, u_short style,
	float width, int color, Boolean in_path)
{
    polyptr *newpoly, poly;
    pathptr *newpath;

    if (in_path && (style & UNCLOSED)) {
	NEW_PATH(newpath, obj);
	pathdefaults(*newpath, 0, 0);
	(*newpath)->style = style;
	(*newpath)->width = width;
	(*newpath)->color = color;
	(*newpath)->parts = 1;
	(*newpath)->plist = (genericptr *)malloc(sizeof(genericptr));
	poly = (polyptr)malloc(sizeof(polygon));
	poly->type = POLYGON;
	*((*newpath)->plist) = (genericptr)poly;
    }
    else {
	NEW_POLY(newpoly, obj);
	poly = *newpoly;
    }
    polydefaults(poly, number, 0, 0);
    poly->style = style;
    poly->width = in_path ? 1.0 : width;
    poly->color = color;
    memcpy(poly->points, points, number * sizeof(XPoint));
}

/* Color for a layer, using the ones that xschem has for a light	*/
/* background.  The main layers for drawing use the default color.	*/

static int layer_color(int layer)
{
    static char *name[] = {NULL, NULL, NULL, NULL, NULL, "#bb2200", "#00ccee",
	"#ff0000", "#888800", "#00aaaa", "#880088", "#00aa00", "#0000cc",
	"#666600", "#557755", "#aa2222", "#7ccc40", "#00ccaa", "#ce0097",
	"#d2d46b", "#ef6158", "#fdb200"};

    if (layer < 0 || layer > 21 || name[layer] == NULL) return DEFAULTCOLOR;
    return addnewcolorentry(xc_alloccolor(name[layer]));
}

/* A line, or a wire, of two points */

typedef struct {
    XPoint p[2];
    int layer;
    float width;
    u_short style;
    Boolean used;
} segment;

static Boolean same_point(XPoint *a, XPoint *b)
{
    return (a->x == b->x && a->y == b->y) ? TRUE : FALSE;
}

/* Find the only other segment with an end at "point".  Returns -1 if	*/
/* there is none, or there is more than one.				*/

static int next_segment(segment *seg, int number, int from, XPoint *point)
{
    int i, found = -1;

    for (i = 0; i < number; i++) {
	if (i == from || seg[i].layer != seg[from].layer ||
		seg[i].width != seg[from].width || seg[i].style != seg[from].style)
	    continue;
	if (!same_point(&seg[i].p[0], point) && !same_point(&seg[i].p[1], point))
	    continue;
	if (found >= 0) return -1;
	found = i;
    }
    return (found >= 0 && !seg[found].used) ? found : -1;
}

/* Join segments into polygons with as many points as possible */

static void draw_segments(objectptr obj, segment *seg, int number, Boolean in_path,
	Boolean use_color)
{
    XPoint *points = (XPoint *)malloc((number + 2) * sizeof(XPoint));
    XPoint *last, tmp;
    long cross;
    int i, j, k, n, pass;

    for (i = 0; i < number; i++) {
	if (seg[i].used) continue;
	seg[i].used = TRUE;
	points[0] = seg[i].p[0];
	points[1] = seg[i].p[1];
	n = 2;

	/* Extend from one end, then turn it around and do the other */

	for (pass = 0; pass < 2; pass++) {
	    j = i;
	    while (1) {
		last = points + n - 1;
		if ((k = next_segment(seg, number, j, last)) < 0) break;
		seg[k].used = TRUE;
		tmp = seg[k].p[same_point(&seg[k].p[0], last) ? 1 : 0];

		/* Leave out a point in the middle of a straight line */

		cross = (long)(last->x - points[n - 2].x) * (tmp.y - last->y) -
			(long)(last->y - points[n - 2].y) * (tmp.x - last->x);
		if (cross == 0 && (long)(last->x - points[n - 2].x) *
			(tmp.x - last->x) + (long)(last->y - points[n - 2].y) *
			(tmp.y - last->y) > 0)
		    n--;
		points[n++] = tmp;
		j = k;
	    }
	    for (j = 0; j < n / 2; j++) {
		tmp = points[j];
		points[j] = points[n - 1 - j];
		points[n - 1 - j] = tmp;
	    }
	}
	xs_polygon(obj, points, n, seg[i].style, seg[i].width,
		use_color ? layer_color(seg[i].layer) : DEFAULTCOLOR, in_path);
    }
    free(points);
}

/* Draw the lines, boxes, polygons and arcs in a file.  "dx" and "dy"	*/
/* are added to all coordinates.  Returns the number of items drawn.	*/

static int draw_graphics(objectptr obj, xsfile *file, double dx, double dy,
	Boolean is_page)
{
    segment *seg;
    record *rec;
    XPoint *points, box[4];
    arcptr *newarc;
    u_short style;
    char *fill;
    int i, j, n, nseg = 0, count = 0;

    seg = (segment *)malloc((file->number + 1) * sizeof(segment));

    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (strchr("LBPA", rec->type) == NULL) continue;
	if (attrib_is(rec->attr, "symbol_ignore", "true") && !is_page) continue;
	if (rec->type == 'B' && rec->layer == PIN_LAYER &&
			get_attrib(rec->attr, "name") != NULL) continue;
	fill = get_attrib(rec->attr, "flags");
	if (fill != NULL && (strstr(fill, "graph") || strstr(fill, "image"))) {
	    num_graphs++;
	    continue;
	}
	count++;
	fill = get_attrib(rec->attr, "fill");
	style = (get_attrib(rec->attr, "dash") != NULL &&
		atoi(get_attrib(rec->attr, "dash")) > 0) ? DASHED : NORMAL;

	switch (rec->type) {
	    case 'L':
		seg[nseg].p[0].x = to_xc(rec->v[0] + dx);
		seg[nseg].p[0].y = to_xc(-rec->v[1] + dy);
		seg[nseg].p[1].x = to_xc(rec->v[2] + dx);
		seg[nseg].p[1].y = to_xc(-rec->v[3] + dy);
		seg[nseg].layer = rec->layer;
		seg[nseg].width = 1.0;
		seg[nseg].style = style | UNCLOSED;
		seg[nseg].used = FALSE;
		if (!same_point(&seg[nseg].p[0], &seg[nseg].p[1])) nseg++;
		break;
	    case 'B':
		box[0].x = box[1].x = to_xc(rec->v[0] + dx);
		box[2].x = box[3].x = to_xc(rec->v[2] + dx);
		box[0].y = box[3].y = to_xc(-rec->v[1] + dy);
		box[1].y = box[2].y = to_xc(-rec->v[3] + dy);
		if (fill != NULL && !strcmp(fill, "full")) style |= FILLED | FILLSOLID;
		xs_polygon(obj, box, 4, style, 1.0, is_page ?
			layer_color(rec->layer) : DEFAULTCOLOR, is_page);
		break;
	    case 'P':
		n = rec->number / 2;
		if (n < 2) break;
		points = (XPoint *)malloc(n * sizeof(XPoint));
		for (j = 0; j < n; j++) {
		    points[j].x = to_xc(rec->v[2 * j] + dx);
		    points[j].y = to_xc(-rec->v[2 * j + 1] + dy);
		}
		if (n > 3 && same_point(points, points + n - 1)) {
		    n--;
		    if (fill != NULL && strcmp(fill, "false"))
			style |= FILLED | FILLSOLID;
		}
		else
		    style |= UNCLOSED;
		xs_polygon(obj, points, n, style, 1.0, is_page ?
			layer_color(rec->layer) : DEFAULTCOLOR, is_page);
		free(points);
		break;
	    case 'A':
		NEW_ARC(newarc, obj);
		arcdefaults(*newarc, to_xc(rec->v[0] + dx), to_xc(-rec->v[1] + dy));
		(*newarc)->radius = (*newarc)->yaxis = abs(to_xc(rec->v[2]));
		(*newarc)->angle1 = rec->v[3];
		(*newarc)->angle2 = rec->v[3] + rec->v[4];
		if (rec->v[4] >= 360.0) {
		    (*newarc)->angle1 = 0;
		    (*newarc)->angle2 = 360;
		    if (fill != NULL && strcmp(fill, "false"))
			style |= FILLED | FILLSOLID;
		}
		else
		    style |= UNCLOSED;
		(*newarc)->style = style;
		(*newarc)->width = 1.0;
		(*newarc)->color = is_page ? layer_color(rec->layer) : DEFAULTCOLOR;
		calcarc(*newarc);
		break;
	}
    }
    draw_segments(obj, seg, nseg, is_page, is_page);
    free(seg);
    return count;
}

/*----------------------------------------------------------------------*/
/* Symbols								*/
/*----------------------------------------------------------------------*/

/* Set "name" to the last part of a file name, without the extension */

static void cell_name(char *name, char *filename)
{
    char *start = strrchr(filename, '/'), *dot;

    snprintf(name, 80, "%.75s", (start == NULL) ? filename : start + 1);
    dot = strrchr(name, '.');
    if (dot != NULL && (!strcmp(dot, ".sym") || !strcmp(dot, ".sch"))) *dot = '\0';
}

static Boolean is_true(char *value)
{
    return (value != NULL && (!strcasecmp(value, "true") || !strcmp(value, "1") ||
		!strcmp(value, "open"))) ? TRUE : FALSE;
}

/* Get the pins, in the order that they are in the netlist */

static int compare_pins(const void *a, const void *b)
{
    return ((sympin *)a)->order - ((sympin *)b)->order;
}

static void get_pins(xssymbol *sym, xsfile *file)
{
    record *rec;
    sympin *pin;
    char *name, *order;
    Boolean ordered = TRUE;
    int i;

    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (rec->type != 'B' || rec->layer != PIN_LAYER) continue;
	if ((name = get_attrib(rec->attr, "name")) == NULL) continue;
	sym->pin = (sympin *)realloc(sym->pin, (sym->npins + 1) * sizeof(sympin));
	pin = sym->pin + sym->npins++;
	pin->name = evaluate(name);
	pin->x = (rec->v[0] + rec->v[2]) / 2;
	pin->y = (rec->v[1] + rec->v[3]) / 2;
	pin->ignore = is_true(get_attrib(rec->attr, "spice_ignore"));
	order = get_attrib(rec->attr, "sim_pinnumber");
	pin->order = (order == NULL) ? 0 : atoi(order);
	if (order == NULL) ordered = FALSE;
    }
    if (ordered && sym->npins > 1)
	qsort(sym->pin, sym->npins, sizeof(sympin), compare_pins);
}

/* Things that are shown in xschem from the results of a simulation, or	*/
/* which are normally hidden						*/

static Boolean is_annotation(record *rec)
{
    char *hide = get_attrib(rec->attr, "hide");

    if (hide != NULL && strcmp(hide, "false")) return TRUE;
    if (strstr(rec->text, "spice_get") != NULL) return TRUE;
    if (strstr(rec->text, "tcleval(") != NULL) return TRUE;
    if (strstr(rec->text, "expr_eng") != NULL) return TRUE;
    if (strstr(rec->text, ":net_name") != NULL) return TRUE;
    if (strstr(rec->text, ":pinnumber") != NULL) return TRUE;
    if (strstr(rec->text, "resolved_net") != NULL) return TRUE;
    return FALSE;
}

/* Text that shows the result of a simulation */

static Boolean is_result(xssymbol *sym, record *rec)
{
    char *hide = get_attrib(rec->attr, "hide");

    if (hide != NULL && strcmp(hide, "false")) return FALSE;
    if (sym->class != SYM_DEVICE) return FALSE;
    if (strstr(rec->text, "[xschem ") != NULL) return FALSE;
    if (strstr(rec->text, "spice_get") != NULL) return TRUE;
    if (strstr(rec->text, "ngspice::") != NULL) return TRUE;
    return (sym->probe && strstr(rec->text, "tcleval(") != NULL) ? TRUE : FALSE;
}

/* Make an expression for it.  All of the work is done by the procedure	*/
/* "xsannotate", which needs the text, the positions of the pins, and	*/
/* the values of the parameters.  The text is encoded, because it is	*/
/* not in the form of an xcircuit expression.				*/

static char *result_expr(xssymbol *sym, char *text)
{
    oparamptr ops;
    char *expr, *out;
    int i, size;

    size = 3 * strlen(text) + 100 + 20 * sym->npins;
    for (ops = sym->obj->params; ops != NULL; ops = ops->next)
	size += 2 * strlen(ops->key) + 6;
    expr = out = (char *)malloc(size);

    out += sprintf(out, "xcircuit::xsannotate ");
    for (; *text != '\0'; text++) {
	if (isalnum(*text) || *text == '_') *out++ = *text;
	else out += sprintf(out, "%%%02x", (u_char)*text);
    }
    out += sprintf(out, " {");
    for (i = 0; i < sym->npins; i++)
	out += sprintf(out, "{%d %d} ", to_xc(sym->pin[i].x), to_xc(-sym->pin[i].y));
    out += sprintf(out, "} {");
    for (ops = sym->obj->params; ops != NULL; ops = ops->next)
	if (strncmp(ops->key, "xschem_", 7))
	    out += sprintf(out, "%s {@%s} ", ops->key, ops->key);
    sprintf(out, "}");
    return expr;
}

/* Which way is a pin from the center of a symbol?  Returns the anchor	*/
/* for a label that is outside of it.					*/

static int pin_anchor(int x, int y, int cx, int cy, int w, int h)
{
    double rx = (double)(x - cx) / max(1, w), ry = (double)(y - cy) / max(1, h);

    if (fabs(rx) >= fabs(ry))
	return (rx < 0) ? (RIGHT | NOTLEFT | NOTBOTTOM) : NOTBOTTOM;
    return (ry < 0) ? (NOTLEFT | NOTBOTTOM | TOP) : NOTLEFT;
}

/* Remove a label that turned out to have nothing in it */

static void remove_if_empty(objectptr obj, labelptr lab)
{
    if (lab->string->nextpart != NULL) return;
    freelabel(lab->string);
    free(lab);
    obj->parts--;
}

/* Find the user library */

static int user_library(void)
{
    return xobjs.numlibs - 1;
}

static void add_to_library(objectptr obj)
{
    int libnum = user_library();

    xobjs.userlibs[libnum].library = (objectptr *)
		realloc(xobjs.userlibs[libnum].library,
		(xobjs.userlibs[libnum].number + 1) * sizeof(objectptr));
    xobjs.userlibs[libnum].library[xobjs.userlibs[libnum].number++] = obj;
    checkname(obj);
}

/* Make parameters for all attributes that the symbol has a use for */

static void make_params(xssymbol *sym, xsfile *file)
{
    attrib *attr;
    char *text, *name, *key, *end, prefix[2];
    int i;

    /* The device name is in two parts, with the default of "?" for the	*/
    /* second one, so that a new device gets a number automatically.	*/

    name = get_attrib(sym->templ, "name");
    sym->prefix = (name != NULL && isalpha(*name)) ? *name : 'X';
    prefix[0] = sym->prefix;
    prefix[1] = '\0';
    add_param(sym->obj, KEY_CLASS, prefix);
    add_param(sym->obj, KEY_INDEX, "?");

    /* Everything that is used by the format or shown in the symbol.	*/
    /* The first pass looks at the format.				*/

    for (i = -1; i < file->number; i++) {
	if (i < 0) text = sym->format;
	else if (file->rec[i].type != 'T' || (is_annotation(file->rec + i) &&
			!is_result(sym, file->rec + i))) continue;
	else text = file->rec[i].text;
	if (text == NULL) continue;

	while ((text = strchr(text, '@')) != NULL) {
	    if (text[1] == '@' || text[1] == '#') {
		text += 2;
		continue;
	    }
	    key = strdup(text + 1);
	    for (end = key; isalnum(*end) || *end == '_'; end++);
	    *end = '\0';
	    text += 1 + strlen(key);
	    if (*key != '\0' && strcmp(key, "symname") && strcmp(key, "pinlist") &&
			strcmp(key, "path") && strcmp(key, "tcleval") &&
			param_key(key) != NULL) {
		name = get_attrib(sym->templ, key);
		if (!strcmp(key, "savecurrent"))
		    add_param(sym->obj, key, "");
		else if (name != NULL || i < 0)
		    add_param(sym->obj, param_key(key), (name == NULL) ? "" : name);
	    }
	    free(key);
	}
    }

    /* The rest of the template, except for what only has a meaning to	*/
    /* xschem								*/

    if (sym->netlisted)
	for (attr = sym->templ; attr != NULL; attr = attr->next)
	    if (param_key(attr->key) != NULL)
		add_param(sym->obj, param_key(attr->key), attr->value);

    /* Attributes that refer to others need those, too */

    for (i = 0; i < 2; i++)
	for (attr = sym->templ; attr != NULL; attr = attr->next) {
	    if (param_key(attr->key) == NULL ||
			match_param(sym->obj, param_key(attr->key)) == NULL) continue;
	    for (text = attr->value; (text = strchr(text, '@')) != NULL; ) {
		key = strdup(++text);
		for (end = key; isalnum(*end) || *end == '_'; end++);
		*end = '\0';
		name = get_attrib(sym->templ, key);
		if (name != NULL && param_key(key) != NULL)
		    add_param(sym->obj, param_key(key), name);
		free(key);
	    }
	}
}

/* Is it one word, which may be a parameter or a pin? */

static Boolean is_word(char *text)
{
    return (*text == '@' && strlen(text) > 1 &&
		strcspn(text, " \t\n[]{}()+-*/") == strlen(text)) ? TRUE : FALSE;
}

/* If the format is in "tcleval(...)" then each command in brackets has	*/
/* to be evaluated.  If it uses the value of a parameter, then it needs	*/
/* to be an expression in the symbol.					*/

static void convert_commands(xssymbol *sym)
{
    char *format = sym->format, *pos, *out, *end, *command, *value, key[20];
    int depth, len, number = 0;

    if (format == NULL || strncmp(format, "tcleval(", 8)) return;
    pos = format + 8;
    if ((end = strrchr(pos, ')')) != NULL) *end = '\0';
    out = strdup("");
    len = 0;

    while (*pos != '\0') {
	command = NULL;
	if (*pos == '[') {
	    for (depth = 0, end = pos; *end != '\0'; end++) {
		if (*end == '[') depth++;
		else if (*end == ']' && --depth == 0) break;
	    }
	    if (*end != '\0') {
		command = (char *)malloc(end - pos + 20);
		sprintf(command, "tcleval(%.*s)", (int)(end - pos + 1), pos);
		pos = end + 1;
	    }
	}
	if (command == NULL) {
	    value = (char *)malloc(2);
	    value[0] = *pos++;
	    value[1] = '\0';
	}
	else
	    value = evaluate(command);

	if (command != NULL && strchr(command, '@') != NULL && !is_word(value)) {
	    free(value);
	    sprintf(key, "xschem_command%d", ++number);
	    add_param(sym->obj, key, command);
	    value = (char *)malloc(strlen(key) + 3);
	    sprintf(value, "@%s\\", key);
	}
	if (command != NULL) free(command);
	out = (char *)realloc(out, len + strlen(value) + 1);
	strcpy(out + len, value);
	len += strlen(value);
	free(value);
    }
    free(sym->format);
    sym->format = out;
}

/* Draw a symbol */

static void make_symbol(xssymbol *sym, xsfile *file, char *dir)
{
    objectptr obj;
    objinstptr inst;
    record *rec;
    labelptr lab;
    float angle;
    char *text, key[20];
    int i, x, y, anchor, count, nexpr = 0;
    int left = 32000, right = -32000, bottom = 32000, top = -32000;

    obj = (objectptr)malloc(sizeof(object));
    initmem(obj);
    snprintf(obj->name, 79, "::%.75s", sym->name);
    obj->schemtype = (sym->class == SYM_NOCONN) ? TRIVIAL : SYMBOL;
    sym->obj = obj;

    count = draw_graphics(obj, file, 0, 0, FALSE);

    if (sym->class == SYM_DEVICE) {
	make_params(sym, file);
	convert_commands(sym);

	for (i = 0; i < file->number; i++) {
	    rec = file->rec + i;
	    if (rec->type != 'T' || (is_annotation(rec) && !is_result(sym, rec)))
		continue;
	    angle = place_text(rec, &anchor);
	    lab = xs_label(obj, NORMAL, to_xc(rec->v[0]), to_xc(-rec->v[1]),
			anchor, rec->v[5] * XS_TEXT);
	    lab->rotation = angle;
	    if (is_result(sym, rec)) {
		oparamptr *last;

		sprintf(key, "xschem_result%d", ++nexpr);
		for (last = &obj->params; *last != NULL; last = &(*last)->next);
		*last = make_new_parameter(key);
		(*last)->type = XC_EXPR;
		(*last)->which = P_SUBSTRING;
		(*last)->parameter.expr = result_expr(sym, rec->text);
		(*last)->next = NULL;
		add_param_ref(&lab->string, key);
		text = get_attrib(rec->attr, "layer");
		if (text != NULL) lab->color = layer_color(atoi(text));
	    }
	    else if (strstr(rec->text, "expr(") != NULL) {
		sprintf(key, "xschem_expr%d", ++nexpr);
		add_param(obj, key, rec->text);
		add_param_ref(&lab->string, key);
	    }
	    else
		add_format(&lab->string, rec->text, sym, FALSE);
	    remove_if_empty(obj, lab);
	    count++;
	}
    }
    else {
	/* The name of the net is put on the page, not in the symbol */
	for (i = 0; i < file->number; i++) {
	    rec = file->rec + i;
	    if (rec->type != 'T' || is_annotation(rec) ||
			strchr(rec->text, '@') != NULL) continue;
	    angle = place_text(rec, &anchor);
	    lab = xs_label(obj, NORMAL, to_xc(rec->v[0]), to_xc(-rec->v[1]),
			anchor, rec->v[5] * XS_TEXT);
	    lab->rotation = angle;
	    add_text(&lab->string, rec->text, FALSE);
	    remove_if_empty(obj, lab);
	    count++;
	}
	if (count == 0) {
	    free(obj);
	    sym->obj = NULL;
	    return;
	}
    }
    UNUSED(dir);

    /* Size of the drawing, not including pins */

    for (i = 0; i < sym->npins; i++) {
	x = to_xc(sym->pin[i].x);
	y = to_xc(-sym->pin[i].y);
	left = min(left, x);
	right = max(right, x);
	bottom = min(bottom, y);
	top = max(top, y);
    }

    if (sym->class == SYM_DEVICE || sym->class == SYM_NOCONN) {
	for (i = 0; i < sym->npins; i++) {
	    x = to_xc(sym->pin[i].x);
	    y = to_xc(-sym->pin[i].y);
	    anchor = pin_anchor(x, y, (left + right) / 2, (top + bottom) / 2,
			right - left, top - bottom);
	    lab = xs_label(obj, LOCAL, x, y, anchor, 0.5);
	    add_part(&lab->string, TEXT_STRING, sym->pin[i].name);
	}

	if (sym->format != NULL && sym->class == SYM_DEVICE) {
	    if (sym->npins == 0) left = right = bottom = 0;
	    text = sym->format + strspn(sym->format, " \t\n");
	    text = strdup(text);
	    for (i = strlen(text); i > 0 && isspace(text[i - 1]); text[--i] = '\0');
	    lab = xs_label(obj, INFO, (left + right) / 2, bottom - 96,
			NOTLEFT | NOTBOTTOM | TOP, 0.5);
	    add_part(&lab->string, TEXT_STRING, "spice:");
	    add_format(&lab->string, text, sym, TRUE);
	    free(text);
	}
    }

    add_to_library(obj);
    inst = addtoinstlist(user_library(), obj, FALSE);
    calcbbox(inst);
}

/* Check that the objects of the symbols are still there, and forget	*/
/* the ones that are not.						*/

static void check_symbols(void)
{
    xssymbol *sym;
    int i, j;

    for (sym = symbols; sym != NULL; sym = sym->next) {
	if (sym->obj == NULL || sym->key[0] == '\0') continue;
	for (i = 0; i < xobjs.numlibs; i++) {
	    for (j = 0; j < xobjs.userlibs[i].number; j++)
		if (xobjs.userlibs[i].library[j] == sym->obj) break;
	    if (j < xobjs.userlibs[i].number) break;
	}
	if (i == xobjs.numlibs || strstr(sym->obj->name, sym->name) == NULL)
	    sym->key[0] = '\0';
	else if (sym->loaded && (sym->obj->symschem == NULL ||
			is_page(sym->obj->symschem) < 0))
	    sym->loaded = FALSE;
    }
}

/* Get the name of a schematic from the attribute "schematic".  Returns	*/
/* NULL if there is none, or if it depends on something in xschem that	*/
/* does not exist here.							*/

static char *alternate_schematic(attrib *attr, char *name)
{
    xssymbol sym;
    char *value, *text = get_attrib(attr, "schematic");

    if (text == NULL) return NULL;
    memset(&sym, 0, sizeof(xssymbol));
    snprintf(sym.name, 80, "%s", name);
    value = substitute(text, &sym, NULL);
    if (*value != '\0' && strcmp(value, "ignore") && strpbrk(value, "[(") == NULL)
	return value;
    free(value);
    return NULL;
}

/* Find a symbol, or read it if this is the first time it is used.	*/
/* "attr" is the attributes of the instance, which may say that it uses	*/
/* another schematic than other instances of the same symbol.		*/

static xssymbol *get_symbol(char *ref, char *dir, attrib *attr, xsfile *embedded)
{
    xssymbol *sym;
    xsfile *file = embedded;
    char *filename, *key, *value, *type, *alternate, *dot, *subdir, name[80];

    cell_name(name, ref);
    alternate = alternate_schematic(attr, name);

    if (!strncmp(ref, "tcleval(", 8)) {	/* The symbol depends on Tcl */
	value = evaluate(ref);
	sym = get_symbol(value, dir, attr, embedded);
	free(value);
	if (alternate != NULL) free(alternate);
	return sym;
    }

    if (embedded != NULL)
	filename = strdup(ref);
    else {
	filename = call_tcl("xcircuit::xschem::find", ref, dir);
	if (filename == NULL && strrchr(ref, '.') == NULL) {
	    value = (char *)malloc(strlen(ref) + 5);
	    sprintf(value, "%s.sym", ref);
	    filename = call_tcl("xcircuit::xschem::find", value, dir);
	    free(value);
	}
    }
    value = (filename == NULL) ? ref : filename;
    key = (char *)malloc(strlen(value) + ((alternate == NULL) ? 0 :
		strlen(alternate)) + 2);
    sprintf(key, "%s|%s", value, (alternate == NULL) ? "" : alternate);

    /* An instance may also have its own format */

    value = get_attrib(attr, "format");
    if (value != NULL) {
	key = (char *)realloc(key, strlen(key) + strlen(value) + 2);
	strcat(key, "|");
	strcat(key, value);
    }

    for (sym = symbols; sym != NULL; sym = sym->next)
	if (!strcmp(sym->key, key)) break;
    if (sym != NULL) {
	free(key);
	if (filename != NULL) free(filename);
	if (alternate != NULL) free(alternate);
	return sym;
    }

    sym = (xssymbol *)xs_calloc(1, sizeof(xssymbol));
    sym->key = key;
    sym->next = symbols;
    symbols = sym;
    strcpy(sym->name, name);

    if (file == NULL && filename != NULL && strstr(filename, ".sch") == NULL)
	file = read_file(filename);
    if (file == NULL) {
	Fprintf(stderr, "Warning:  xschem symbol \"%s\" was not found\n", ref);
	sym->class = SYM_MISSING;
	if (filename != NULL) free(filename);
	if (alternate != NULL) free(alternate);
	return sym;
    }

    sym->global = parse_attribs(file->global);
    sym->templ = parse_attribs(get_attrib(sym->global, "template"));
    sym->format = get_attrib(attr, "format");
    if (sym->format == NULL) sym->format = get_attrib(sym->global, "format");
    if (sym->format != NULL) sym->format = strdup(sym->format);
    if (sym->format != NULL && strspn(sym->format, " \t\n") == strlen(sym->format)) {
	free(sym->format);
	sym->format = NULL;
    }
    get_pins(sym, file);

    type = evaluate(get_attrib(sym->global, "type"));
    if (type == NULL) type = strdup("");
    sym->probe = (!strcmp(type, "probe") || !strcmp(type, "ngprobe")) ? TRUE : FALSE;
    sym->class = SYM_DEVICE;
    if (!strcmp(type, "ipin") || !strcmp(type, "opin") || !strcmp(type, "iopin"))
	sym->class = SYM_PORT;
    else if (!strcmp(type, "label")) sym->class = SYM_LABEL;
    else if (!strcmp(type, "noconn")) sym->class = SYM_NOCONN;
    else if (!strcmp(type, "netlist_commands")) sym->class = SYM_COMMANDS;
    else if (!strcmp(type, "bus_tap")) sym->class = SYM_TAP;
    else if (!strcmp(type, "launcher")) sym->class = SYM_IGNORE;
    if ((sym->class == SYM_PORT || sym->class == SYM_LABEL) && sym->npins == 0)
	sym->class = SYM_IGNORE;
    if (sym->class == SYM_TAP && sym->npins != 2) sym->class = SYM_IGNORE;

    /* Is there a schematic for it? */

    sym->definition = evaluate(get_attrib(sym->global, "spice_sym_def"));
    if (sym->definition != NULL && *sym->definition == '\0') {
	free(sym->definition);
	sym->definition = NULL;
    }
    if (!strcmp(type, "subcircuit") && sym->definition == NULL && embedded == NULL &&
		!is_true(get_attrib(sym->global, "spice_primitive")) &&
		!is_true(get_attrib(sym->global, "spice_stop"))) {
	if (alternate != NULL) {
	    cell_name(sym->name, alternate);	/* Without any extension */
	    if ((dot = strrchr(sym->name, '.')) != NULL) *dot = '\0';
	}
	else if (!attrib_is(sym->global, "default_schematic", "ignore")) {
	    alternate = alternate_schematic(sym->global, name);
	    if (alternate == NULL) {
		alternate = strdup(filename);
		dot = strrchr(alternate, '.');
		if (dot != NULL) strcpy(dot, ".sch");
	    }
	}
	if (alternate != NULL) {
	    subdir = strdup(filename);
	    if ((dot = strrchr(subdir, '/')) != NULL) *dot = '\0';
	    sym->schematic = call_tcl("xcircuit::xschem::find", alternate, subdir);

	    /* If there is no such file, then it is another name for the	*/
	    /* subcircuit in the usual one.					*/

	    if (sym->schematic == NULL) {
		value = (char *)malloc(strlen(filename) + 5);
		strcpy(value, filename);
		dot = strrchr(value, '.');
		strcpy((dot != NULL) ? dot : value + strlen(value), ".sch");
		sym->schematic = call_tcl("xcircuit::xschem::find", value, subdir);
		free(value);
	    }
	    free(subdir);
	}
	sym->netlisted = (sym->schematic != NULL) ? TRUE : FALSE;
    }

    if (sym->class == SYM_DEVICE || sym->class == SYM_LABEL ||
		sym->class == SYM_NOCONN)
	make_symbol(sym, file, dir);

    if (embedded == NULL) free_file(file);
    free(type);
    if (filename != NULL) free(filename);
    if (alternate != NULL) free(alternate);
    return sym;
}

/*----------------------------------------------------------------------*/
/* Schematics								*/
/*----------------------------------------------------------------------*/

/* Location in a symbol to a location on the page, as used by xschem */

static void instance_point(record *rec, double x, double y, double *rx, double *ry)
{
    double tmp;
    int i;

    if (rec->flip) x = -x;
    for (i = 0; i < (rec->rot & 3); i++) {
	tmp = x;
	x = -y;
	y = tmp;
    }
    *rx = rec->v[0] + x;
    *ry = rec->v[1] + y;
}

/* Text for the netlist, and where to draw it */

typedef struct {
    objectptr page;
    double dx, dy;		/* Added to all coordinates */
    int below;			/* Position for text not shown in xschem */
    int number;			/* Order of info labels */
    char **global;		/* Names of the global nets */
    int nglobals;
    Boolean is_top;
} sheet;

/* Add an info label.  If "x" and "y" are NULL, then put it below the	*/
/* drawing.								*/

static void add_info(sheet *sh, char *prefix, char *text, int *x, int *y,
	double scale)
{
    objectptr page = sh->page;
    labelptr lab;
    char *copy, *ptr;
    int lines = 1;

    text += strspn(text, " \t");
    while (*text == '\n') text += 1 + strspn(text + 1, " \t");
    if (*text == '\0') return;
    copy = strdup(text);
    for (ptr = copy + strlen(copy); ptr > copy && isspace(*(ptr - 1)); *(--ptr) = '\0');
    for (ptr = copy; *ptr != '\0'; ptr++) if (*ptr == '\n') lines++;

    lab = xs_label(page, INFO, (x == NULL) ? 0 : *x, (y == NULL) ? sh->below : *y,
		NOTBOTTOM | TOP, scale);
    set_font(lab, "Courier");
    add_part(&lab->string, TEXT_STRING, prefix);
    add_text(&lab->string, copy, TRUE);
    if (y == NULL) sh->below -= (int)((lines + 1) * 40 * scale);
    free(copy);
}

/* Is a point on a wire? */

static Boolean on_wire(record *rec, double x, double y)
{
    double length = hypot(rec->v[2] - rec->v[0], rec->v[3] - rec->v[1]);
    double sum = hypot(x - rec->v[0], y - rec->v[1]) +
		hypot(x - rec->v[2], y - rec->v[3]);

    return (sum - length < 0.01) ? TRUE : FALSE;
}

/* Number the nets, by finding which wires touch each other.  "net" has	*/
/* one value for each record in the file.  Records other than wires get	*/
/* the value -1.							*/

static int *number_nets(xsfile *file)
{
    int *net = (int *)malloc((file->number + 1) * sizeof(int));
    int *wire = (int *)malloc((file->number + 1) * sizeof(int));
    record *a, *b;
    int i, j, k, old, new, nwires = 0;

    for (i = 0; i < file->number; i++) {
	net[i] = -1;
	if (file->rec[i].type != 'N') continue;
	net[i] = i;
	a = file->rec + i;
	for (j = 0; j < nwires; j++) {
	    if (net[wire[j]] == net[i]) continue;
	    b = file->rec + wire[j];
	    if (on_wire(a, b->v[0], b->v[1]) || on_wire(a, b->v[2], b->v[3]) ||
			on_wire(b, a->v[0], a->v[1]) || on_wire(b, a->v[2], a->v[3])) {
		old = net[i];
		new = net[wire[j]];
		net[i] = new;
		for (k = 0; k < nwires; k++)
		    if (net[wire[k]] == old) net[wire[k]] = new;
	    }
	}
	wire[nwires++] = i;
    }
    free(wire);
    return net;
}

/* Return the number of the net at a point, or -1 if there is no wire */

static int net_at(xsfile *file, int *net, double x, double y)
{
    int i;

    for (i = 0; i < file->number; i++)
	if (net[i] >= 0 && on_wire(file->rec + i, x, y)) return net[i];
    return -1;
}

/* A pin or a label, and the net that it is on */

typedef struct {
    double x, y;
    int net;
    int size;			/* Size of a bus pin, or 0 for a label	*/
    char *name;			/* Name of the net, for a label		*/
} netpin;

/* Find the nets of all pins and labels.  "number" is set to the size of */
/* the list.								*/

static netpin *find_net_pins(xsfile *file, xssymbol **symlist, int *number)
{
    int *net = number_nets(file);
    netpin *pins = NULL, *pin;
    xssymbol *sym;
    record *rec;
    char *name, **bits;
    int i, j;

    *number = 0;
    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (rec->type != 'C' || (sym = symlist[i]) == NULL) continue;
	if (sym->class != SYM_LABEL && sym->class != SYM_PORT &&
			sym->class != SYM_DEVICE) continue;
	for (j = 0; j < sym->npins; j++) {
	    pins = (netpin *)realloc(pins, (*number + 1) * sizeof(netpin));
	    pin = pins + (*number)++;
	    instance_point(rec, sym->pin[j].x, sym->pin[j].y, &pin->x, &pin->y);
	    pin->net = net_at(file, net, pin->x, pin->y);
	    pin->size = 0;
	    pin->name = NULL;
	    if (sym->class == SYM_DEVICE) {
		bits = expandbundle(sym->pin[j].name, &pin->size);
		freebundle(bits, pin->size);
		name = get_attrib(rec->attr, "name");
		if (name != NULL && strpbrk(name, "[,*") != NULL) pin->size = 1;
	    }
	    else {
		pin->name = get_attrib(rec->attr, "lab");
		break;
	    }
	}
    }
    free(net);
    return pins;
}

/* Is a pin at this point, or on the net that is there? */

static Boolean connected(netpin *pin, double x, double y, int net)
{
    if (net >= 0) return (pin->net == net) ? TRUE : FALSE;
    return (fabs(pin->x - x) < 0.01 && fabs(pin->y - y) < 0.01) ? TRUE : FALSE;
}

/* Find the name of the net at a point */

static char *net_name_at(xsfile *file, netpin *pins, int number, double x, double y)
{
    int *net = number_nets(file);
    int i, netnum = net_at(file, net, x, y);

    free(net);
    for (i = 0; i < number; i++)
	if (pins[i].name != NULL && connected(pins + i, x, y, netnum))
	    return pins[i].name;
    return NULL;
}

/* In xcircuit, a name without brackets on a wire which only connects to */
/* the bus pins of symbols is the name of the whole bus.  In xschem, it	*/
/* is a single wire that connects to every pin of the bus.  Return the	*/
/* size of the smallest bus pin on the net of a label at this point, or	*/
/* 1 if there are any other pins on the net or there are no pins at all. */

static int bus_size_at(netpin *pins, int number, double x, double y)
{
    int i, netnum = -1, size = 0;

    for (i = 0; i < number; i++)
	if (pins[i].size == 0 && connected(pins + i, x, y, -1)) {
	    netnum = pins[i].net;
	    break;
	}
    for (i = 0; i < number; i++) {
	if (pins[i].size == 0 || !connected(pins + i, x, y, netnum)) continue;
	if (pins[i].size == 1) return 1;
	if (size == 0 || pins[i].size < size) size = pins[i].size;
    }
    return max(1, size);
}

/* Put the name of a net at a pin.  "rec" is the instance of the symbol	*/
/* for the label, and "file" is the contents of that symbol, which shows */
/* where the text goes.  A port of the schematic has a circle.		*/

static void draw_net_label(sheet *sh, record *rec, double x, double y, char *name,
	double textx, double texty, int rot, double scale, Boolean circle,
	Boolean global)
{
    static float angle[4] = {180.0, 270.0, 0.0, 90.0};
    objectptr cobj;
    objinstptr *newinst;
    labelptr lab;
    int anchor = 0, side, px = to_xc(x + sh->dx), py = to_xc(-y + sh->dy);
    double cx, cy;

    /* Direction to the center of the text, where "y" goes down */

    instance_point(rec, textx, texty, &cx, &cy);
    cx -= x;
    cy -= y;
    if (rec->rot & 1) rot++;

    if (circle && (cobj = NameToObject("circle", NULL, FALSE)) != NULL) {
	scale = max(scale, 0.7);	/* Smaller text is too close to it */
	if (rot & 1) side = (cy < 0) ? 1 : 3;
	else side = (cx < 0) ? 0 : 2;
	NEW_OBJINST(newinst, sh->page);
	instancedefaults(*newinst, cobj, px, py);
	(*newinst)->rotation = angle[side];
	(*newinst)->color = DEFAULTCOLOR;
	if (side == 0) px -= 16;
	else if (side == 1) py += 16;
	else if (side == 2) px += 16;
	else py -= 16;
    }

    if (rot & 1) {
	/* Reads from the bottom to the top */
	if (cy > 0) anchor |= RIGHT | NOTLEFT;
	if (fabs(cx) < 5) anchor |= NOTBOTTOM;
	else if (cx > 0) anchor |= NOTBOTTOM | TOP;
    }
    else {
	if (cx < 0) anchor |= RIGHT | NOTLEFT;
	if (fabs(cy) < 5) anchor |= NOTBOTTOM;
	else if (cy > 0) anchor |= NOTBOTTOM | TOP;
    }
    lab = xs_label(sh->page, global ? GLOBAL : LOCAL, px, py, anchor, scale);
    if (rot & 1) lab->rotation = 270.0;
    add_part(&lab->string, TEXT_STRING, name);
}

/* Where the text "@lab" of a symbol is.  The position is the center of	*/
/* a line of text that is long enough to show which way it goes.	*/

typedef struct {
    double x, y, scale;
    int rot;
} labelspot;

static void find_label_text(xssymbol *sym, char *dir, xsfile *embedded,
	labelspot *spot)
{
    xsfile *file = embedded;
    record *rec;
    char *filename;
    double along, across, tmp;
    int i, j;

    spot->x = (sym->class == SYM_PORT) ? -20 : 0;
    spot->y = 0;
    spot->rot = 0;
    spot->scale = 0.33;

    if (file == NULL) {
	filename = strdup(sym->key);
	*strchr(filename, '|') = '\0';
	file = read_file(filename);
	free(filename);
	if (file == NULL) return;
    }
    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (rec->type != 'T' || strcmp(rec->text, "@lab")) continue;
	along = rec->flip ? -40 : 40;
	across = 24.0 * rec->v[5];
	if (attrib_is(rec->attr, "vcenter", "true")) across = 0;
	for (j = 0; j < (rec->rot & 3); j++) {
	    tmp = along;
	    along = -across;
	    across = tmp;
	}
	spot->x = rec->v[0] + along - sym->pin[0].x;
	spot->y = rec->v[1] + across - sym->pin[0].y;
	spot->rot = rec->rot;
	spot->scale = rec->v[5];
	break;
    }
    UNUSED(dir);
    if (embedded == NULL) free_file(file);
}

static Boolean is_global(sheet *sh, char *name)
{
    int i;

    for (i = 0; i < sh->nglobals; i++)
	if (!strcmp(sh->global[i], name)) return TRUE;
    return FALSE;
}

/* Remove the first letter of a device name from each name in a bundle	*/
/* of devices.  It is in a separate parameter.				*/

static char *name_index(char *name)
{
    char *index = (char *)malloc(strlen(name) + 1), *out = index;
    char letter = *name;
    int depth = 0;
    Boolean start = TRUE;

    for (; *name != '\0'; name++) {
	if (start && *name == letter) {
	    start = FALSE;
	    continue;
	}
	start = FALSE;
	if (*name == '[') depth++;
	else if (*name == ']') depth--;
	else if (*name == ',' && depth == 0) start = TRUE;
	*out++ = *name;
    }
    *out = '\0';
    return index;
}

/* Place a symbol, and set its parameters */

static void draw_instance(sheet *sh, record *rec, xssymbol *sym)
{
    objinstptr *newinst, inst;
    attrib *attr;
    char *name, *value, *key, *ptr, letter[2];

    if (sym->obj == NULL) return;
    NEW_OBJINST(newinst, sh->page);
    inst = *newinst;
    instancedefaults(inst, sym->obj, to_xc(rec->v[0] + sh->dx),
		to_xc(-rec->v[1] + sh->dy));
    inst->rotation = 90.0 * (rec->rot & 3);
    inst->scale = rec->flip ? -1.0 : 1.0;
    inst->color = DEFAULTCOLOR;
    if (sym->class != SYM_DEVICE) {
	if (sym->class != SYM_NOCONN) inst->style |= INST_NONETLIST;
	return;
    }
    if (sym->format == NULL || (!sh->is_top &&
		is_true(get_attrib(rec->attr, "only_toplevel"))))
	inst->style |= INST_NONETLIST;

    name = evaluate(get_attrib(rec->attr, "name"));
    if (name == NULL || *name == '\0') {
	if (name != NULL) free(name);
	name = get_attrib(sym->templ, "name");
	name = strdup((name == NULL) ? "" : name);
    }

    for (attr = rec->attr; attr != NULL; attr = attr->next) {
	key = param_key(attr->key);
	if (key == NULL) continue;
	if (strcmp(key, "savecurrent"))
	    add_inst_param(inst, key, attr->value);
    }

    /* This one adds another line to the netlist */

    value = get_attrib(rec->attr, "savecurrent");
    if (value == NULL) value = get_attrib(sym->templ, "savecurrent");
    if (is_true(value)) {
	value = (char *)malloc(strlen(name) + 16);
	sprintf(value, "\n.save i(%s)", name);
	for (ptr = value; *ptr != '\0'; ptr++) *ptr = tolower(*ptr);
	add_inst_param(inst, "savecurrent", value);
	free(value);
    }

    if (*name != '\0') {
	letter[0] = *name;
	letter[1] = '\0';
	add_inst_param(inst, KEY_CLASS, letter);
	value = name_index(name);
	add_inst_param(inst, KEY_INDEX, value);
	free(value);
    }
    free(name);

    value = evaluate(get_attrib(rec->attr, "spice_ignore"));
    if (value == NULL) value = evaluate(get_attrib(sym->global, "spice_ignore"));
    if (value != NULL) {
	if (is_true(value) || !strcmp(value, "short")) inst->style |= INST_NONETLIST;
	free(value);
    }
}

/* Draw a dot where three or more wires meet */

static void draw_dots(objectptr page, segment *seg, int number)
{
    objectptr dotobj = finddot();
    objinstptr *newinst;
    XPoint *point;
    long cross;
    int i, j, k, count;

    if (dotobj == NULL) return;
    for (i = 0; i < 2 * number; i++) {
	point = &seg[i / 2].p[i % 2];
	for (j = 0; j < i; j++)			/* Seen this one before */
	    if (same_point(&seg[j / 2].p[j % 2], point)) break;
	if (j < i) continue;
	for (count = k = 0; k < number; k++) {
	    XPoint *a = &seg[k].p[0], *b = &seg[k].p[1];
	    if (same_point(a, point) || same_point(b, point)) count++;
	    else if (point->x >= min(a->x, b->x) && point->x <= max(a->x, b->x) &&
			point->y >= min(a->y, b->y) && point->y <= max(a->y, b->y)) {
		cross = (long)(b->x - a->x) * (point->y - a->y) -
			(long)(b->y - a->y) * (point->x - a->x);
		if (cross == 0) count += 2;
	    }
	}
	if (count >= 3) {
	    NEW_OBJINST(newinst, page);
	    instancedefaults(*newinst, dotobj, point->x, point->y);
	    (*newinst)->color = DEFAULTCOLOR;
	}
    }
}

/* Find where to put the origin, so that the drawing fits into the range */
/* of coordinates.  Returns FALSE if it is too big.			*/

static Boolean find_origin(xsfile *file, double *dx, double *dy, int *below)
{
    record *rec;
    double left = 1e9, right = -1e9, top = -1e9, bottom = 1e9, x, y;
    int i, j, n;

    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (strchr("LBPNTC", rec->type) == NULL) continue;
	n = (rec->type == 'T' || rec->type == 'C') ? 1 : rec->number / 2;
	for (j = 0; j < n; j++) {
	    x = rec->v[2 * j];
	    y = -rec->v[2 * j + 1];
	    left = min(left, x);
	    right = max(right, x);
	    bottom = min(bottom, y);
	    top = max(top, y);
	}
    }
    *dx = *dy = 0;
    *below = 0;
    if (left > right) return TRUE;
    if (max(right - left, top - bottom) * XS_SCALE > 2 * XS_LIMIT) return FALSE;
    if (max(-left, right) * XS_SCALE > XS_LIMIT)
	*dx = -10 * floor((left + right) / 20);
    if (max(-bottom, top) * XS_SCALE > XS_LIMIT)
	*dy = -10 * floor((bottom + top) / 20);
    *below = to_xc(bottom + *dy) - 200;
    return TRUE;
}

/* The line that starts the definition of a subcircuit.  This has pins	*/
/* and parameters in the same order as the call.			*/

static char *subckt_line(xssymbol *sym)
{
    char *line = (char *)malloc(1), *format, *end, *key, **name, *extra, *text;
    attrib *attr;
    int i, j, k, number, len = 0, column = 0;

#define ADD_WORD(word) { \
	int n = strlen(word); \
	line = (char *)realloc(line, len + n + 5); \
	if (column > 0 && column + n > 72) { \
	    strcpy(line + len, "\n+"); \
	    len += 2; \
	    column = 0; \
	} \
	sprintf(line + len, "%s%s", (len > 0) ? " " : "", word); \
	len += strlen(line + len); \
	column += n + 1; \
    }

    ADD_WORD(".subckt");
    ADD_WORD(sym->name);

    extra = get_attrib(sym->global, "extra");
    for (format = sym->format; format != NULL && *format != '\0'; ) {
	if (*format == '\\' && *(format + 1) != '\0') {
	    format += 2;
	    continue;
	}
	if (*format != '@') {
	    format++;
	    continue;
	}
	for (end = format + 1; *end == '@'; end++);
	for (; *end != '\0' && !is_space(*end) && *end != '@' && *end != '%' &&
		*end != '\\'; end++);
	key = strdup(format + 1);
	key[end - format - 1] = '\0';
	format = end;
	if (!strcmp(key, "symname")) {
	    free(key);
	    break;
	}
	if (!strcmp(key, "pinlist") || *key == '@' || *key == '#') {
	    for (i = 0; i < sym->npins; i++) {
		if (sym->pin[i].ignore) continue;
		if (*key == '@' && strcmp(sym->pin[i].name, key + 1)) continue;
		if (*key == '#' && atoi(key + 1) != i &&
				strcmp(sym->pin[i].name, key + 1)) continue;
		for (j = 0; j < i; j++)
		    if (!strcmp(sym->pin[i].name, sym->pin[j].name)) break;
		if (j < i) continue;
		name = expandbundle(sym->pin[i].name, &number);
		for (k = 0; k < number; k++) ADD_WORD(name[k]);
		freebundle(name, number);
	    }
	}
	else if (strcmp(key, "name") && strcmp(key, "spiceprefix") &&
			(*end == '\0' || is_space(*end) || *end == '@'))
	    ADD_WORD(key);
	free(key);
    }

    for (attr = sym->templ; attr != NULL; attr = attr->next) {
	if (!strcmp(attr->key, "name") || !strcmp(attr->key, "spiceprefix")) continue;
	if (!strcmp(attr->key, "m")) continue;	/* SPICE has this for any call */
	if (extra != NULL && strstr(extra, attr->key) != NULL) continue;
	text = (char *)malloc(strlen(attr->key) + strlen(attr->value) + 2);
	sprintf(text, "%s=%s", attr->key, attr->value);
	ADD_WORD(text);
	free(text);
    }
    return line;
}

/* Text of the netlist commands that is in an instance */

static void draw_commands(sheet *sh, record *rec, xssymbol *sym)
{
    char prefix[20], *format, *text, *place, *shown;
    int x, y;
    Boolean visible;

    format = get_attrib(rec->attr, "format");
    if (format == NULL) format = sym->format;
    if (format == NULL) format = "@value";
    text = substitute(format, sym, rec->attr);

    /* This word is also replaced in the text itself, if it uses Tcl */

    while (strstr(format, "tcleval(") != NULL &&
		(place = strstr(text, "@schname")) != NULL) {
	char *name = evaluate(
		"tcleval([file rootname [file tail [xschem get schname]]])");
	char *rest = place + 8;

	if (*rest == '\\') rest++;
	*place = '\0';
	shown = (char *)malloc(strlen(text) + strlen(name) + strlen(rest) + 1);
	sprintf(shown, "%s%s%s", text, name, rest);
	free(name);
	free(text);
	text = shown;
    }
    x = to_xc(rec->v[0] + sh->dx);
    y = to_xc(-rec->v[1] + sh->dy);

    /* Text is not meant for the netlist if it is disabled, or if it is	*/
    /* only for the top level of a circuit.				*/

    shown = evaluate(get_attrib(rec->attr, "spice_ignore"));
    if ((is_true(get_attrib(rec->attr, "only_toplevel")) && !sh->is_top) ||
		is_true(shown)) {
	labelptr lab = xs_label(sh->page, NORMAL, x, y, NOTBOTTOM | TOP, 0.4);
	set_font(lab, "Courier");
	add_text(&lab->string, text, FALSE);
	remove_if_empty(sh->page, lab);
    }
    else {
	place = get_attrib(rec->attr, "place");
	if (place == NULL) place = get_attrib(sym->global, "place");
	if (place != NULL && !strcmp(place, "header")) strcpy(prefix, "spice@:");
	else if (place != NULL && !strcmp(place, "end"))
	    sprintf(prefix, "spice-%d:", ++sh->number);
	else
	    sprintf(prefix, "spice%d:", ++sh->number);

	/* If xschem does not show the text, then there may not be any	*/
	/* room for it where the symbol is.				*/

	visible = (strstr(sym->name, "shown") != NULL &&
			strstr(sym->name, "not_shown") == NULL) ? TRUE : FALSE;
	add_info(sh, prefix, text, visible ? &x : NULL, visible ? &y : NULL, 0.45);
    }
    if (shown != NULL) free(shown);
    free(text);
}

/* Names of all global nets of this import, for the ".GLOBAL" statement	*/

static char **all_globals = NULL;
static int num_globals = 0;

static void add_name(char ***list, int *number, char *name)
{
    int i;

    for (i = 0; i < *number; i++)
	if (!strcmp((*list)[i], name)) return;
    *list = (char **)realloc(*list, (*number + 1) * sizeof(char *));
    (*list)[(*number)++] = strdup(name);
}

/* Draw the schematic in "file" on the current page.  If "parent" is not */
/* NULL then it is the symbol that this is the schematic of.		*/

static Boolean draw_schematic(xsfile *file, char *filename, xssymbol *parent)
{
    sheet sh;
    record *rec;
    xssymbol *sym, **symlist;
    segment *seg;
    labelptr lab;
    labelspot spot;
    char *dir, *text, *name, *value, **models = NULL;
    double x, y, px, py;
    float angle;
    int i, j, anchor, nseg = 0, nmodels = 0, npins = 0;
    netpin *pins;
    Boolean has_bus = FALSE;

    memset(&sh, 0, sizeof(sheet));
    sh.page = topobject;
    sh.is_top = (parent == NULL) ? TRUE : FALSE;
    sh.number = 1;
    if (!find_origin(file, &sh.dx, &sh.dy, &sh.below)) {
	Wprintf("Schematic %s is too large for a page.", filename);
	return FALSE;
    }

    dir = strdup(filename);
    if ((text = strrchr(dir, '/')) != NULL) *text = '\0';
    else strcpy(dir, ".");

    free(call_tcl("xcircuit::xschem::schematic", filename, NULL));
    symlist = (xssymbol **)xs_calloc(file->number + 1, sizeof(xssymbol *));
    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (rec->type != 'C') continue;
	sym = symlist[i] = get_symbol(rec->text, dir, rec->attr, rec->embedded);
	if (sym->class == SYM_MISSING) num_missing++;
	for (j = 0; j < sym->npins; j++)
	    if (strpbrk(sym->pin[j].name, "[,*") != NULL) has_bus = TRUE;
	if (sym->class == SYM_TAP) has_bus = TRUE;
	if (sym->class == SYM_LABEL && (is_true(get_attrib(rec->attr, "global")) ||
		(get_attrib(rec->attr, "global") == NULL &&
		is_true(get_attrib(sym->global, "global"))))) {
	    name = get_attrib(rec->attr, "lab");
	    if (name == NULL) name = get_attrib(sym->templ, "lab");
	    if (name != NULL && *name != '\0') {
		value = evaluate(name);
		add_name(&sh.global, &sh.nglobals, value);
		if (strcmp(value, "0")) add_name(&all_globals, &num_globals, value);
		free(value);
	    }
	}
    }

    draw_graphics(sh.page, file, sh.dx, sh.dy, TRUE);

    /* Text */

    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (rec->type != 'T' || is_annotation(rec)) continue;
	angle = place_text(rec, &anchor);
	lab = xs_label(sh.page, NORMAL, to_xc(rec->v[0] + sh.dx),
		to_xc(-rec->v[1] + sh.dy), anchor, rec->v[5] * XS_TEXT);
	lab->rotation = angle;
	name = get_attrib(rec->attr, "layer");
	if (name != NULL) lab->color = layer_color(atoi(name));
	name = get_attrib(rec->attr, "font");
	if (name != NULL && !strncmp(name, "Mono", 4)) set_font(lab, "Courier");
	add_text(&lab->string, rec->text, FALSE);
	remove_if_empty(sh.page, lab);
    }

    /* Wires.  If the pins of a symbol are to be shorted together, then	*/
    /* add wires between them.						*/

    seg = (segment *)malloc((file->number + 1) * sizeof(segment));
    for (i = 0; i < file->number; i++) {
	rec = file->rec + i;
	if (rec->type != 'N') continue;
	seg[nseg].p[0].x = to_xc(rec->v[0] + sh.dx);
	seg[nseg].p[0].y = to_xc(-rec->v[1] + sh.dy);
	seg[nseg].p[1].x = to_xc(rec->v[2] + sh.dx);
	seg[nseg].p[1].y = to_xc(-rec->v[3] + sh.dy);
	seg[nseg].layer = 0;
	seg[nseg].width = attrib_is(rec->attr, "bus", "true") ? 3.0 : 1.0;
	seg[nseg].style = UNCLOSED;
	seg[nseg].used = FALSE;
	if (!same_point(&seg[nseg].p[0], &seg[nseg].p[1])) nseg++;
    }
    draw_dots(sh.page, seg, nseg);
    draw_segments(sh.page, seg, nseg, FALSE, FALSE);
    free(seg);

    /* Symbols and net names */

    pins = has_bus ? find_net_pins(file, symlist, &npins) : NULL;

    for (i = 0; i < file->number; i++) {
	if ((sym = symlist[i]) == NULL) continue;
	rec = file->rec + i;

	switch (sym->class) {
	    case SYM_DEVICE:
		draw_instance(&sh, rec, sym);
		value = evaluate(get_attrib(rec->attr, "spice_ignore"));
		if (value == NULL)
		    value = evaluate(get_attrib(sym->global, "spice_ignore"));
		if (value != NULL && !strcmp(value, "short")) {
		    num_shorted++;
		    for (j = 0; j < sym->npins; j++) {
			XPoint ends[2];
			instance_point(rec, sym->pin[j].x, sym->pin[j].y, &px, &py);
			ends[1].x = to_xc(px + sh.dx);
			ends[1].y = to_xc(-py + sh.dy);
			if (j > 0) xs_polygon(sh.page, ends, 2, UNCLOSED, 1.0,
				layer_color(PIN_LAYER), FALSE);
			ends[0] = ends[1];
		    }
		}
		if (value != NULL) free(value);

		text = get_attrib(rec->attr, "device_model");
		if (text == NULL || *text == '\0')
		    text = get_attrib(sym->global, "device_model");
		if (text != NULL) {
		    value = substitute(text, sym, rec->attr);
		    j = nmodels;
		    add_name(&models, &nmodels, value);
		    if (nmodels > j) {
			char prefix[20];
			sprintf(prefix, "spice%d:", ++sh.number);
			add_info(&sh, prefix, value, NULL, NULL, 0.45);
		    }
		    free(value);
		}
		break;

	    case SYM_LABEL: case SYM_PORT:
		draw_instance(&sh, rec, sym);
		name = get_attrib(rec->attr, "lab");
		if (name == NULL) name = get_attrib(sym->templ, "lab");
		if (name == NULL || *name == '\0') break;
		value = evaluate(name);
		find_label_text(sym, dir, rec->embedded, &spot);
		instance_point(rec, sym->pin[0].x, sym->pin[0].y, &x, &y);
		if (has_bus && strpbrk(value, "[,*") == NULL &&
			!is_global(&sh, value) &&
			(j = bus_size_at(pins, npins, x, y)) > 1) {
		    text = (char *)malloc(strlen(value) + 12);
		    sprintf(text, "%d*%s", j, value);
		    free(value);
		    value = text;
		}
		draw_net_label(&sh, rec, x, y, value,
			spot.x + sym->pin[0].x, spot.y + sym->pin[0].y,
			spot.rot, spot.scale * XS_TEXT,
			(sym->class == SYM_PORT) ? TRUE : FALSE,
			is_global(&sh, value));
		free(value);
		break;

	    case SYM_TAP:
		/* Pins are the wire and the bus, in that order.  The	*/
		/* name of the wire is that of the bus with other	*/
		/* numbers in the brackets.				*/

		instance_point(rec, sym->pin[1].x, sym->pin[1].y, &x, &y);
		instance_point(rec, sym->pin[0].x, sym->pin[0].y, &px, &py);
		xs_polygon(sh.page, (XPoint []){{to_xc(x + sh.dx), to_xc(-y + sh.dy)},
			{to_xc(px + sh.dx), to_xc(-py + sh.dy)}}, 2, UNCLOSED, 1.0,
			DEFAULTCOLOR, TRUE);
		value = net_name_at(file, pins, npins, x, y);
		name = get_attrib(rec->attr, "lab");
		if (name == NULL) name = get_attrib(sym->templ, "lab");
		if (name == NULL) break;
		if (value == NULL) break;
		text = (char *)malloc(strlen(name) + strlen(value) + 1);
		strcpy(text, value);
		if (strchr(text, '[') != NULL) *strchr(text, '[') = '\0';
		strcat(text, name);
		draw_net_label(&sh, rec, px, py, text, sym->pin[0].x + 40,
			sym->pin[0].y, 0, 0.27 * XS_TEXT, FALSE, FALSE);
		free(text);
		break;

	    case SYM_NOCONN:

		/* This says that a pin is meant to be open, which has	*/
		/* no use in xcircuit.  But if it is on an array or a	*/
		/* bus and is not an array itself, then it connects all	*/
		/* of the pins to a single wire.			*/

		name = get_attrib(rec->attr, "name");
		if (name != NULL) {
		    char **names = expandbundle(name, &j);
		    freebundle(names, j);
		    if (j > 1) break;
		}
		draw_instance(&sh, rec, sym);
		break;

	    case SYM_COMMANDS:
		draw_commands(&sh, rec, sym);
		break;
	}
    }

    if (pins != NULL) free(pins);

    if (file->spice != NULL) {
	char prefix[20];
	sprintf(prefix, "spice%d:", ++sh.number);
	add_info(&sh, prefix, file->spice, NULL, NULL, 0.45);
    }

    /* Text for symbols that are defined by something other than a schematic */

    for (i = 0; i < file->number; i++) {
	if ((sym = symlist[i]) == NULL || sym->definition == NULL) continue;
	j = nmodels;
	add_name(&models, &nmodels, sym->definition);
	if (nmodels > j) {
	    char prefix[20];
	    sprintf(prefix, "spice%d:", ++sh.number);
	    add_info(&sh, prefix, sym->definition, NULL, NULL, 0.45);
	}
    }

    if (parent != NULL) {
	text = subckt_line(parent);
	add_info(&sh, "spice1:", text, NULL, NULL, 0.45);
	add_info(&sh, "spice-1:", ".ends", NULL, NULL, 0.45);
	free(text);
    }

    while (nmodels > 0) free(models[--nmodels]);
    if (models != NULL) free(models);
    while (sh.nglobals > 0) free(sh.global[--sh.nglobals]);
    if (sh.global != NULL) free(sh.global);
    free(symlist);
    free(dir);
    return TRUE;
}

/* Go to the first blank page, or make a new one.  Page "reserved" is	*/
/* left alone.								*/

static void go_to_blank_page(int reserved)
{
    objectptr pageobj;
    int i;

    for (i = 0; i < xobjs.pages; i++) {
	if (i == reserved) continue;
	if (xobjs.pagelist[i]->pageinst == NULL) break;
	pageobj = xobjs.pagelist[i]->pageinst->thisobject;
	if (pageobj->parts == 0 && pageobj->symschem == NULL) break;
    }
    newpage((short)((i < xobjs.pages) ? i : 255));
}

static void finish_page(char *name)
{
    if (name != NULL) {
	snprintf(topobject->name, 79, "%.75s", name);
	while (checkpagename(topobject) < 0);
    }
    renamepage(areawin->page);
    calcbbox(areawin->topinstance);
    centerview(areawin->topinstance);
    incr_changes(topobject);
}

/*----------------------------------------------------------------------*/
/* Read an xschem schematic, and the schematics of all of its		*/
/* subcircuits, or a single symbol.  Returns FALSE if the file could not */
/* be read.								*/
/*----------------------------------------------------------------------*/

Boolean importxschem(char *filename)
{
    xsfile *file;
    xssymbol *sym;
    objinstptr *newinst;
    char *path, name[80], *dir;
    short *pages = NULL;
    int startpage = areawin->page, i;
    Boolean is_symbol, result = TRUE;

    path = strdup(filename);
    if (strlen(path) < STRSIZE) {	/* Home directory and variables */
	path = (char *)realloc(path, STRSIZE);
	xc_tilde_expand(path, STRSIZE - 1);
	while (xc_variable_expand(path, STRSIZE - 1));
    }

    num_graphs = num_missing = num_shorted = num_pages = 0;
    free(call_tcl("xcircuit::xschem::start", path, NULL));
    check_symbols();

    is_symbol = (strlen(path) > 4 && !strcmp(path + strlen(path) - 4, ".sym")) ?
		TRUE : FALSE;

    file = read_file(path);
    if (file != NULL && !file->has_version && !is_symbol) {
	free_file(file);
	file = NULL;
    }
    if (file == NULL) {
	Wprintf("File \"%s\" is not an xschem file, or can't be read.", path);
	free(path);
	return FALSE;
    }
    areawin->buschar = '[';
    cell_name(name, path);

    if (is_symbol) {
	free_file(file);
	dir = call_tcl("file", "dirname", path);
	sym = get_symbol(path, dir, NULL, NULL);
	if (dir != NULL) free(dir);
	if (sym->obj != NULL) {
	    NEW_OBJINST(newinst, topobject);
	    instancedefaults(*newinst, sym->obj, 0, 0);
	    calcbboxinst(*newinst);
	    finish_page(NULL);
	    composelib(LIBRARY + user_library());
	}
	else
	    Wprintf("Symbol %s has nothing to draw.", name);
	free(path);
	return TRUE;
    }

    if (topobject->parts > 0 || topobject->symschem != NULL) {
	go_to_blank_page(-1);
	startpage = areawin->page;
    }

    if (draw_schematic(file, path, NULL)) {
	finish_page(name);
	pages = (short *)malloc(sizeof(short));
	pages[num_pages++] = startpage;

	/* Subcircuits.  Each may add more symbols to the list. */

	while (1) {
	    xsfile *subfile;

	    for (sym = symbols; sym != NULL; sym = sym->next)
		if (sym->key[0] != '\0' && sym->netlisted && !sym->loaded &&
				sym->obj != NULL) break;
	    if (sym == NULL) break;
	    sym->loaded = TRUE;
	    if ((subfile = read_file(sym->schematic)) == NULL) continue;
	    go_to_blank_page(startpage);
	    if (draw_schematic(subfile, sym->schematic, sym)) {
		schemassoc(topobject, sym->obj);
		finish_page(NULL);
		pages = (short *)realloc(pages, (num_pages + 1) * sizeof(short));
		pages[num_pages++] = areawin->page;
	    }
	    free_file(subfile);
	}
	newpage(startpage);

	if (num_globals > 0) {
	    sheet sh;
	    char *text;
	    int len = 0;

	    memset(&sh, 0, sizeof(sheet));
	    sh.page = topobject;
	    sh.below = topobject->bbox.lowerleft.y - 64;
	    for (i = 0; i < num_globals; i++) len += strlen(all_globals[i]) + 9;
	    text = (char *)malloc(len + 1);
	    for (*text = '\0', i = 0; i < num_globals; i++)
		sprintf(text + strlen(text), "%s.GLOBAL %s", (i > 0) ? "\n" : "",
			all_globals[i]);
	    add_info(&sh, "spice@:", text, NULL, NULL, 0.45);
	    free(text);
	    finish_page(NULL);
	}
    }
    else
	result = FALSE;

    while (num_globals > 0) free(all_globals[--num_globals]);
    if (all_globals != NULL) free(all_globals);
    all_globals = NULL;

    /* More than one page can't be saved as an encapsulated drawing, so	*/
    /* scale each one to fit the paper.					*/

    for (i = 0; i < num_pages && num_pages > 1; i++) {
	newpage(pages[i]);
	xobjs.pagelist[pages[i]]->pmode = 3;
	autoscale(pages[i]);
    }
    if (num_pages > 1) newpage(startpage);
    if (pages != NULL) free(pages);
    composelib(LIBRARY + user_library());

    if (num_graphs > 0)
	Fprintf(stdout, "Left out %d waveform graph%s or image%s.\n", num_graphs,
		(num_graphs > 1) ? "s" : "", (num_graphs > 1) ? "s" : "");
    if (num_missing > 0)
	Fprintf(stdout, "Left out %d symbol%s that could not be found.\n",
		num_missing, (num_missing > 1) ? "s" : "");
    if (result)
	Wprintf("Read xschem schematic %s, %d page%s.", name, num_pages,
		(num_pages == 1) ? "" : "s");
    free_file(file);
    free(path);
    return result;
}

#endif /* TCL_WRAPPER && !HAVE_PYTHON */
