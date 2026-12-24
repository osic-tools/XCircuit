/* xcircspice.c --- implements routine ReadSpice() for xcircuit
 * SPICE import.
 * Conrad Ziesler, Tim Edwards
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#include "debug.h"
#include "scanner.h"
#include "netlist_spice.h"

#define fprintf tcl_printf

/*--------------------------------------------------------------*/
/* Get the node name from a node structure			*/
/*--------------------------------------------------------------*/

char *node(node_t n)
{
  char *p;
  p=n->str;
  return p;
}

/*--------------------------------------------------------------*/
/* Make a pass through the internal representation of the	*/
/* SPICE input file and translate to the internal		*/
/* representation of the schematic generator (see asg.c).	*/
/*--------------------------------------------------------------*/

extern void asg_clear(void);
extern void asg_add_device(char *, char *);
extern void asg_add_pin(char *, char *);
extern void asg_add_pin_number(int, char *);
extern void asg_add_param(char *, char *);
extern void asg_open_library(void);
extern void asg_close_library(void);
extern int asg_library_type(char *, int);
extern int asg_add_library_device(char *, char *, int, char **, int, char **, char **);

/* Parameters:  device index is the name without its leading letter;	*/
/* "36.1fF" is split into value "36.1" and units "f".			*/

static void add_index(char *name)
{
   asg_add_param("index", name + 1);
}

static void add_value(char *str)
{
   char val[64], units[8];
   char *p;
   strtod(str, &p);
   if (p == str || (p - str) > 60) {
      asg_add_param("value", str);
      asg_add_param("units", "");
      return;
   }
   strncpy(val, str, p - str);
   val[p - str] = 0;
   units[0] = 0;
   if (!strncmp(p, "meg", 3)) strcpy(units, "meg");
   else if (*p && strchr("fpnumkgt", *p)) { units[0] = *p; units[1] = 0; }
   asg_add_param("value", val);
   asg_add_param("units", units);
}

static char *card_value(card_t *cp, char *key)
{
   for (; cp != NULL; cp = cp->next)
      if (cp->str && cp->val && !strcmp(cp->str, key)) return cp->val;
   return NULL;
}

/*--------------------------------------------------------------*/
/* PDK devices are usually subcircuits.  Recognize them by name	*/
/* and draw them with the generic symbols.  The first match in	*/
/* the table is used.  Extra nodes (such as the substrate of a	*/
/* resistor) are not drawn.					*/
/*--------------------------------------------------------------*/

/* The source and drain of a MOSFET can be exchanged, except in the	*/
/* high-voltage types with an extended drain.				*/

static int is_symmetric(char *model)
{
    static char *extended[] = {"20v0", "16v0", "asym", "ldmos", NULL};
    char **ep;

    for (ep = extended; *ep != NULL; ep++)
	if (strstr(model, *ep) != NULL) return 0;
    return 1;
}

extern int asg_bulk_supply(char *, int);

/* Netlists from a layout have the source and drain in any order.  If	*/
/* one of them is the supply, then it is the source.			*/

static void fix_source(int ptype, node_t *nodes, char *model)
{
    node_t drain = nodes[0];

    if (asg_bulk_supply(node(drain), ptype) &&
		!asg_bulk_supply(node(nodes[2]), ptype) && is_symmetric(model)) {
	nodes[0] = nodes[2];
	nodes[2] = drain;
    }
}

/* Add a MOSFET.  The bulk pin is only drawn if it is not connected to	*/
/* the supply that is usual for the type of device.			*/

static void add_mosfet(char *name, int ptype, node_t *nodes)
{
    char *bulk = node(nodes[3]);
    char *drain = node(nodes[0]), *source = node(nodes[2]);

    if (asg_bulk_supply(bulk, ptype)) {
	asg_add_device(name, ptype ? "PMOS3" : "NMOS3");
	asg_add_pin("D", drain);
	asg_add_pin("G", node(nodes[1]));
	asg_add_pin("S", source);
	asg_add_param("bulk", bulk);
    }
    else {
	asg_add_device(name, ptype ? "PMOS" : "MSFET");
	asg_add_pin("D", drain);
	asg_add_pin("G", node(nodes[1]));
	asg_add_pin("S", source);
	asg_add_pin("B", bulk);
    }
}

typedef struct {
    char *match;	/* Part of the subcircuit name */
    char *symbol;	/* Object in the asg_spice library */
    char letter;	/* SPICE device type of the symbol */
    int nodes;		/* Number of nodes used */
    char *pins[4];	/* Pin names, in node order */
} pdkmap_t;

static pdkmap_t pdkmap[] = {
    {"cap_",  "CAPC",  'c', 2, {"1", "2", NULL, NULL}},	/* Before "nmos" */
    {"nfet",  "MSFET", 'm', 4, {"D", "G", "S", "B"}},
    {"nmos",  "MSFET", 'm', 4, {"D", "G", "S", "B"}},
    {"pfet",  "PMOS",  'm', 4, {"D", "G", "S", "B"}},
    {"pmos",  "PMOS",  'm', 4, {"D", "G", "S", "B"}},
    {"npn",   "NPN",   'q', 3, {"C", "B", "E", NULL}},
    {"pnp",   "PNP",   'q', 3, {"C", "B", "E", NULL}},
    {"diode", "DIODE", 'd', 2, {"P", "M", NULL, NULL}},
    {"antenna", "DIODE", 'd', 2, {"P", "M", NULL, NULL}},
    {"res_",  "RESTR", 'r', 2, {"1", "2", NULL, NULL}},
    {"polyf_", "RESTR", 'r', 2, {"1", "2", NULL, NULL}},
    {"plus_u", "RESTR", 'r', 2, {"1", "2", NULL, NULL}},
    {"rhigh", "RESTR", 'r', 2, {"1", "2", NULL, NULL}},
    {"rppd",  "RESTR", 'r', 2, {"1", "2", NULL, NULL}},
    {"rsil",  "RESTR", 'r', 2, {"1", "2", NULL, NULL}},
    {NULL}
};

/* Devices which have a symbol in a library.  See asg/symbol.c.  The	*/
/* tables here are only used if there is none.				*/

static pdkmap_t library_nmos = {NULL, "MSFET", 'm', 4};
static pdkmap_t library_pmos = {NULL, "PMOS", 'm', 4};
static pdkmap_t library_bipolar = {NULL, "NPN", 'q', 3};
static pdkmap_t library_other = {NULL, NULL, 'x', 2};

/* Known PDK prefixes, so that a user's own "my_nmos_switch" is not matched */

static char *pdkprefix[] = {"sky130_fd_pr__", "sg13_", NULL};

/* The devices of some PDKs (gf180mcu, and the passive devices of	*/
/* sg13g2) have no prefix.  These are the starts of their names.	*/

static char *pdkname[] = {"nfet_0", "pfet_0", "cap_mim_", "cap_nmos_",
    "cap_pmos_", "cap_cmim", "cap_cmom", "ppolyf_", "npolyf_", "nplus_u",
    "pplus_u", "diode_nd2ps", "diode_pd2nw", "npn_1", "npn_0", "pnp_1",
    "pnp_0", "rhigh", "rppd", "rsil", "npn13g2", "pnpmpa", "dantenna",
    "dpantenna", NULL};

static int is_empty(subckt_t *ckt)
{
    return (ckt->nm + ckt->nc + ckt->nr + ckt->nl + ckt->nv + ckt->ni +
		ckt->nx) == 0;
}

/* Get the model name.  If it is followed by a number (the area of a	*/
/* diode or bipolar transistor) then the parser took it for a node.	*/

static char *call_model(x_t *xp, int nodes)
{
    char *sub = xp->rest->str;

    if (!strncmp(xp->deck->card->str, "x~", 2) && (xp->nn > nodes) &&
		(isdigit(*sub) || (*sub == '.'))) return node(xp->nodes[xp->nn - 1]);
    return sub;
}

/* Find the table entry for a subcircuit call, or NULL if it is not a	*/
/* PDK device.  Magic makes cells with names like "sg13_lv_nmos_X2QW8R"	*/
/* which are defined in the file, and so are not devices.		*/

static pdkmap_t *find_pdk_device(x_t *xp)
{
    pdkmap_t *pm;
    char *sub = xp->rest->str, **pre, *base = NULL;

    if (!strncmp(xp->deck->card->str, "x~", 2)) {	/* See read_deck() */
	switch (xp->deck->card->str[2]) {
	    case 'd': base = "diode"; break;
	    default:
		base = (strstr(call_model(xp, 3), "pnp") != NULL) ? "pnp" : "npn";
		break;
	}
    }
    else {
	if ((xp->xp != NULL) && !is_empty(xp->xp)) return NULL;
	switch (asg_library_type(sub, xp->nn)) {
	    case 1: return &library_nmos;
	    case 2: return &library_pmos;
	    case 3: return &library_bipolar;
	    case 4: return &library_other;
	}
    }
    for (pre = pdkprefix; *pre != NULL; pre++)
	if (!strncmp(sub, *pre, strlen(*pre))) base = sub + strlen(*pre);
    if (base == NULL)
	for (pre = pdkname; *pre != NULL; pre++)
	    if (!strncmp(sub, *pre, strlen(*pre))) base = sub;
    if (base == NULL) return NULL;

    for (pm = pdkmap; pm->match != NULL; pm++)
	if (strstr(base, pm->match) != NULL) break;
    return ((pm->match == NULL) || (xp->nn < pm->nodes)) ? NULL : pm;
}

/* Index of a device in a subcircuit call:  "XM3" is drawn as M3 */

static char *call_index(char *name, char letter)
{
    if (*name == 'x') {
	name++;
	if (*name == '~') name++;
	if (*name != letter) return name;
    }
    return name + 1;
}

/* Get the multiplier of a device.  Returns 0 if it is not a number */

static double get_mult(card_t *cp)
{
    char *m = card_value(cp, "m"), *end;
    double value;

    if (m == NULL) return 1.0;
    value = strtod(m, &end);
    return ((end == m) || (*end != 0)) ? 0.0 : value;
}

/* The multiplier is one parameter, "m=4", so that nothing is drawn	*/
/* when it is not needed.						*/

static void add_mult(double mult, card_t *cp)
{
    char text[128];

    if (mult == 1.0) return;
    if (mult == 0.0) snprintf(text, sizeof(text), "m=%s", card_value(cp, "m"));
    else snprintf(text, sizeof(text), "m=%g", mult);
    asg_add_param("mult", text);
}

/* Use a library symbol for a device, if there is one */

#define MAX_LIB_KEYS 32

static int add_library_device(char *name, char *model, int nn, node_t *nodes,
	card_t *card, double mult)
{
    char **names, *keys[MAX_LIB_KEYS], *values[MAX_LIB_KEYS], total[32];
    card_t *cp;
    int i, n = 0, result;

    /* The names given to D and Q cards by read_deck() */
    if (!strncmp(name, "x~", 2)) name += 2;

    /* The total multiplier of devices in parallel replaces its own */
    if (mult > 0.0) {
	snprintf(total, sizeof(total), "%g", mult);
	keys[n] = "m";
	values[n++] = total;
    }
    for (cp = card; (cp != NULL) && (n < MAX_LIB_KEYS); cp = cp->next) {
	if ((cp->str == NULL) || (cp->val == NULL)) continue;
	if (!strcmp(cp->str, "mult") || !strcmp(cp->str, "par") ||
			((mult > 0.0) && !strcmp(cp->str, "m")))
	    continue;
	keys[n] = cp->str;
	values[n++] = cp->val;
    }
    names = (char **)malloc((nn + 1) * sizeof(char *));
    for (i = 0; i < nn; i++) names[i] = node(nodes[i]);
    result = asg_add_library_device(name, model, nn, names, n, keys, values);
    free(names);
    return result;
}

/* Passive devices of a PDK */

static void add_call(x_t *, double, int);

static void add_pdk_passive(x_t *xp, pdkmap_t *pm)
{
    char *name = xp->deck->card->str, *w, *l, size[128];
    card_t *card = xp->deck->card;

    if (add_library_device(name, call_model(xp, 2), xp->nn, xp->nodes, card,
		get_mult(card))) return;

    /* A library symbol which cannot show all of the parameters */
    if (pm->symbol == NULL) {
	add_call(xp, get_mult(card), 0);
	return;
    }
    asg_add_device(name, pm->symbol);
    asg_add_pin(pm->pins[0], node(xp->nodes[0]));
    asg_add_pin(pm->pins[1], node(xp->nodes[1]));

    asg_add_param("index", call_index(name, pm->letter));
    asg_add_param("model", call_model(xp, 2));
    if (((w = card_value(card, "w")) == NULL) &&
		((w = card_value(card, "r_width")) == NULL))
	w = card_value(card, "c_width");
    if (((l = card_value(card, "l")) == NULL) &&
		((l = card_value(card, "r_length")) == NULL))
	l = card_value(card, "c_length");
    if ((pm->letter == 'r') || (pm->letter == 'c')) {
	snprintf(size, sizeof(size), "%s%s%s", w ? w : "", (w && l) ? "x" : "",
		l ? l : "");
	asg_add_param("value", size);
	asg_add_param("units", "");
    }
    add_mult(get_mult(card), card);
}

/*--------------------------------------------------------------*/
/* Transistors.  Those which are in parallel and have the same	*/
/* parameters are drawn as one symbol with a multiplier.	*/
/*--------------------------------------------------------------*/

typedef struct {
    char *name;
    char *symbol;		/* NULL for a MOSFET */
    int ptype;
    int nn;			/* Number of nodes used, 4 or 3 */
    int nall;			/* Number of nodes in the netlist */
    node_t *nodes;
    char *model;
    card_t *card;		/* Where to look for parameters */
    double mult;		/* Total multiplier, 0 if not a number */
    int merged;			/* Is part of another transistor */
    int strip;			/* Drop the array index from the name */
} tran_t;

/* Parameters that must be the same.  Areas and perimeters are not	*/
/* checked, because they depend on how the layout shares diffusions.	*/

static char *tranparams[] = {"w", "l", "nf", "ng", NULL};

static int same_value(char *a, char *b)
{
    char *enda, *endb;
    double va, vb;

    if ((a == NULL) || (b == NULL)) return a == b;
    if (!strcmp(a, b)) return 1;
    va = strtod(a, &enda);
    vb = strtod(b, &endb);
    return (enda != a) && (endb != b) && (va == vb) && !strcmp(enda, endb);
}

static int is_parallel(tran_t *a, tran_t *b)
{
    int i;

    if ((a->nn != b->nn) || (a->nodes[1] != b->nodes[1])) return 0;
    if ((a->nodes[0] != b->nodes[0]) || (a->nodes[2] != b->nodes[2])) {
	if ((a->nn != 4) || !is_symmetric(a->model) || (a->nodes[0] != b->nodes[2]) ||
		(a->nodes[2] != b->nodes[0])) return 0;
    }
    if (a->nall != b->nall) return 0;
    for (i = 3; i < a->nall; i++)
	if (a->nodes[i] != b->nodes[i]) return 0;
    if ((a->mult == 0.0) || (b->mult == 0.0)) return 0;
    if (strcmp(a->model, b->model)) return 0;
    for (i = 0; tranparams[i] != NULL; i++)
	if (!same_value(card_value(a->card, tranparams[i]),
		card_value(b->card, tranparams[i]))) return 0;
    return 1;
}

/* Length of a device name without an array index such as "[3]" */

static int base_length(char *name)
{
    char *p = strrchr(name, '[');

    return ((p == NULL) || (p == name)) ? strlen(name) : p - name;
}

static void merge_parallel(tran_t *tr, int n)
{
    int i, j, len;

    for (i = 0; i < n; i++) {
	if (tr[i].merged) continue;
	for (j = i + 1; j < n; j++) {
	    if (tr[j].merged || !is_parallel(tr + i, tr + j)) continue;
	    tr[i].mult += tr[j].mult;
	    tr[j].merged = 1;
	}
    }

    /* If all of "M1[3:0]" was combined then call it "M1" */
    for (i = 0; i < n; i++) {
	len = base_length(tr[i].name);
	if (tr[i].merged || (tr[i].name[len] == 0)) continue;
	tr[i].strip = 1;
	for (j = 0; j < n; j++)
	    if ((j != i) && !tr[j].merged && (base_length(tr[j].name) == len) &&
			!strncmp(tr[i].name, tr[j].name, len)) tr[i].strip = 0;
    }
}

static void add_transistor(tran_t *tr)
{
    char *name = strdup(tr->name);

    if (tr->strip) name[base_length(name)] = 0;
    if (tr->nn == 4) fix_source(tr->ptype, tr->nodes, tr->model);
    if (add_library_device(name, tr->model, tr->nall, tr->nodes, tr->card,
		tr->mult)) {
	free(name);
	return;
    }
    if (tr->nn == 4)
	add_mosfet(name, tr->ptype, tr->nodes);
    else {
	asg_add_device(name, tr->symbol);
	asg_add_pin("C", node(tr->nodes[0]));
	asg_add_pin("B", node(tr->nodes[1]));
	asg_add_pin("E", node(tr->nodes[2]));
    }

    asg_add_param("index", call_index(name, (tr->nn == 4) ? 'm' : 'q'));
    asg_add_param("model", tr->model);
    asg_add_param("width", card_value(tr->card, "w"));
    asg_add_param("length", card_value(tr->card, "l"));
    add_mult(tr->mult, tr->card);
    free(name);
}

/*--------------------------------------------------------------*/
/* Subcircuits which have already been drawn, in the order that	*/
/* they were finished.						*/
/*--------------------------------------------------------------*/

typedef struct cell_st {
    subckt_t *ckt;
    char *name;			/* Name in the SPICE file */
    char *symbol;		/* Name of the xcircuit object */
    int npins;
    char **pins;
    struct cell_st *next;
} cell_t;

extern char *asg_make_symbol(char *, int, char **);
extern char *asg_find_symbol(char *);
extern int asg_new_page(int, int);
extern void asg_goto_page(int);
extern void asg_route_page(void);
extern void asg_finish_subckt(char *, int, char **);

static cell_t *cells = NULL;

static cell_t *find_cell(subckt_t *ckt, char *name)
{
    cell_t *cp;

    for (cp = cells; cp != NULL; cp = cp->next)
	if ((ckt != NULL) ? (cp->ckt == ckt) :
		((cp->ckt == NULL) && !strcmp(cp->name, name))) return cp;
    return NULL;
}

/* Record a cell.  "pins" is NULL to number the pins from 1 */

static cell_t *new_cell(subckt_t *ckt, char *name, int npins, node_t *pins)
{
    cell_t *cp = (cell_t *)calloc(1, sizeof(cell_t));
    char number[16];
    int i;

    cp->ckt = ckt;
    cp->name = strdup(name);
    cp->npins = npins;
    cp->pins = (char **)malloc((npins + 1) * sizeof(char *));
    for (i = 0; i < npins; i++) {
	sprintf(number, "%d", i + 1);
	cp->pins[i] = strdup((pins != NULL) ? node(pins[i]) : number);
    }
    cp->next = cells;
    cells = cp;
    return cp;
}

static void free_cells(void)
{
    cell_t *cp;
    int i;

    while ((cp = cells) != NULL) {
	cells = cp->next;
	for (i = 0; i < cp->npins; i++) free(cp->pins[i]);
	free(cp->pins);
	free(cp->name);
	free(cp);
    }
}

/* Subcircuit calls in parallel are also combined, if they have the	*/
/* same parameters.  Symbols from a library have no multiplier.		*/

static int same_call(x_t *a, x_t *b)
{
    card_t *ca, *cb;
    int i;

    if (a->nn != b->nn) return 0;
    for (i = 0; i < a->nn; i++)
	if (a->nodes[i] != b->nodes[i]) return 0;
    if (strcmp(a->rest->str, b->rest->str)) return 0;
    if ((get_mult(a->rest) == 0.0) || (get_mult(b->rest) == 0.0)) return 0;
    for (ca = a->rest->next, cb = b->rest->next; ca && cb;
		ca = ca->next, cb = cb->next) {
	if ((ca->str == NULL) || (cb->str == NULL)) return 0;
	if (strcmp(ca->str, cb->str)) return 0;
	if (!strcmp(ca->str, "m")) continue;
	if ((ca->val == NULL) || (cb->val == NULL)) {
	    if (ca->val != cb->val) return 0;
	}
	else if (strcmp(ca->val, cb->val)) return 0;
    }
    return (ca == NULL) && (cb == NULL);
}

/* A call to a subcircuit.  "mult" is the total of those in parallel,	*/
/* and "strip" is set to drop the array index from the name.		*/

static void add_call(x_t *xp, double mult, int strip)
{
    cell_t *cp = NULL;
    char *name = xp->deck->card->str, *sub = xp->rest->str, *symbol;
    int i;

    if (strip) {
	name = strdup(name);
	name[base_length(name)] = 0;
    }
    if (xp->xp != NULL) cp = find_cell(xp->xp, NULL);
    if (cp == NULL) {
	/* Not defined in the file:  use a library object or a plain box */
	cp = find_cell(NULL, sub);
	if ((cp == NULL) && ((symbol = asg_find_symbol(sub)) != NULL)) {
	    asg_add_device(name, symbol);
	    for (i = 0; i < xp->nn; i++)
		asg_add_pin_number(i, node(xp->nodes[i]));
	    add_index(name);
	    return;
	}
	if (cp == NULL) {
	    cp = new_cell(NULL, sub, xp->nn, NULL);
	    cp->symbol = asg_make_symbol(sub, cp->npins, cp->pins);
	}
    }
    if (cp->npins != xp->nn)
	fprintf(stderr, "SPICE import: %s has %d nodes but %s has %d pins\n",
		name, xp->nn, sub, cp->npins);

    asg_add_device(name, cp->symbol);
    for (i = 0; (i < xp->nn) && (i < cp->npins); i++)
	asg_add_pin(cp->pins[i], node(xp->nodes[i]));
    add_index(name);
    add_mult(mult, xp->rest);
    if (strip) free(name);
}

/* All subcircuit calls of a circuit that are not PDK devices */

static void add_calls(subckt_t *ckt)
{
    double *mult;
    char *merged, *ni, *nj;
    int i, j, len, strip;

    mult = (double *)calloc(ckt->nx + 1, sizeof(double));
    merged = (char *)calloc(ckt->nx + 1, 1);
    for (i = 0; i < ckt->nx; i++) {
	if (find_pdk_device(&ckt->x[i]) != NULL) merged[i] = 1;
	mult[i] = get_mult(ckt->x[i].rest);
    }
    for (i = 0; i < ckt->nx; i++) {
	if (merged[i]) continue;
	/* Library symbols cannot show a multiplier */
	if ((ckt->x[i].xp == NULL) && !find_cell(NULL, ckt->x[i].rest->str) &&
		(asg_find_symbol(ckt->x[i].rest->str) != NULL)) continue;
	for (j = i + 1; j < ckt->nx; j++) {
	    if (merged[j] || !same_call(&ckt->x[i], &ckt->x[j])) continue;
	    mult[i] += mult[j];
	    merged[j] = 1;
	}
    }
    for (i = 0; i < ckt->nx; i++) {
	if (merged[i]) continue;
	ni = ckt->x[i].deck->card->str;
	len = base_length(ni);
	strip = (ni[len] != 0);
	for (j = 0; strip && (j < ckt->nx); j++) {
	    nj = ckt->x[j].deck->card->str;
	    if ((j != i) && !merged[j] && (base_length(nj) == len) &&
			!strncmp(ni, nj, len)) strip = 0;
	}
	add_call(&ckt->x[i], mult[i], strip);
    }
    free(mult);
    free(merged);
}

/*--------------------------------------------------------------*/
/* Pass the devices of one circuit to the generator	*/
/*--------------------------------------------------------------*/

static void add_devices(subckt_t *ckt)
{
      int j, n = 0;
      tran_t *tran, *tr;
      pdkmap_t *pm;

      /* Collect the transistors, and combine those in parallel */
      /* (to be done---use model information to determine if this is a	*/
      /* pMOS or nMOS device).						*/

      tran = (tran_t *)calloc(ckt->nm + ckt->nx + 1, sizeof(tran_t));
      for (j = 0; j < ckt->nm; j++) {
	 tr = tran + n++;
	 tr->name = ckt->m[j].deck->card->str;
	 tr->ptype = (ckt->m[j].type == 'p');
	 tr->nn = tr->nall = 4;
	 tr->nodes = ckt->m[j].nodes;
	 tr->model = ckt->m[j].rest->str;
	 tr->card = ckt->m[j].rest;
	 tr->mult = get_mult(tr->card);
      }
      for (j = 0; j < ckt->nx; j++) {
	 pm = find_pdk_device(&ckt->x[j]);
	 if ((pm == NULL) || (pm->nodes < 3)) continue;
	 tr = tran + n++;
	 tr->name = ckt->x[j].deck->card->str;
	 tr->symbol = pm->symbol;
	 tr->ptype = !strcmp(pm->symbol, "PMOS");
	 tr->nn = pm->nodes;
	 tr->nall = ckt->x[j].nn;
	 tr->nodes = ckt->x[j].nodes;
	 tr->model = call_model(&ckt->x[j], tr->nn);
	 tr->card = ckt->x[j].deck->card;
	 tr->mult = get_mult(tr->card);
      }
      merge_parallel(tran, n);

      for (tr = tran; tr < tran + n; tr++)
	 if (!tr->merged) add_transistor(tr);
      free(tran);

      /* Loop through circuit capacitor devices */
      for(j = 0; j < ckt->nc; j++) {
	 if (add_library_device(ckt->c[j].deck->card->str,
			ckt->c[j].rest->str, 2, ckt->c[j].nodes, ckt->c[j].rest,
			get_mult(ckt->c[j].rest))) continue;
	 asg_add_device(ckt->c[j].deck->card->str, "CAPC");
	 asg_add_pin("1", node(ckt->c[j].nodes[0]));
	 asg_add_pin("2", node(ckt->c[j].nodes[1]));
	 add_index(ckt->c[j].deck->card->str);
	 add_value(ckt->c[j].rest->str);
	 add_mult(get_mult(ckt->c[j].rest), ckt->c[j].rest);
      }

      /* Loop through circuit resistor devices */
      for (j = 0; j < ckt->nr; j++)
      {
	 if (add_library_device(ckt->r[j].deck->card->str,
			ckt->r[j].rest->str, 2, ckt->r[j].nodes, ckt->r[j].rest,
			get_mult(ckt->r[j].rest))) continue;
	 asg_add_device(ckt->r[j].deck->card->str, "RESTR");
	 asg_add_pin("1", node(ckt->r[j].nodes[0]));
	 asg_add_pin("2", node(ckt->r[j].nodes[1]));
	 add_index(ckt->r[j].deck->card->str);
	 add_value(ckt->r[j].rest->str);
	 add_mult(get_mult(ckt->r[j].rest), ckt->r[j].rest);
      }

      /* Loop through circuit inductor devices */
      for (j = 0; j < ckt->nl; j++)
      {
	 asg_add_device(ckt->l[j].deck->card->str, "INDR");
	 asg_add_pin("1", node(ckt->l[j].nodes[0]));
	 asg_add_pin("2", node(ckt->l[j].nodes[1]));
	 add_index(ckt->l[j].deck->card->str);
	 add_value(ckt->l[j].rest->str);
      }

      /* Loop through circuit voltage sources */
      for (j = 0; j < ckt->nv; j++)
      {
	 asg_add_device(ckt->v[j].deck->card->str, "VAMP");
	 asg_add_pin("P", node(ckt->v[j].nodes[0]));
	 asg_add_pin("M", node(ckt->v[j].nodes[1]));
	 add_index(ckt->v[j].deck->card->str);
	 add_value(ckt->v[j].rest->str);
      }

      /* Loop through circuit current sources */
      for (j = 0; j < ckt->ni; j++)
      {
	 asg_add_device(ckt->i[j].deck->card->str, "IAMP");
	 asg_add_pin("P", node(ckt->i[j].nodes[0]));
	 asg_add_pin("M", node(ckt->i[j].nodes[1]));
	 add_index(ckt->i[j].deck->card->str);
	 add_value(ckt->i[j].rest->str);
      }

      /* Loop through circuit subcircuit calls */
      for (j = 0; j < ckt->nx; j++)
      {
	 pm = find_pdk_device(&ckt->x[j]);
	 if ((pm != NULL) && (pm->nodes < 3)) add_pdk_passive(&ckt->x[j], pm);
      }
      add_calls(ckt);
}

/*--------------------------------------------------------------*/
/* Draw a subcircuit on its own page, after any that it calls.	*/
/* "last" is the subcircuit to put on the page where the import	*/
/* was started, or NULL.					*/
/*--------------------------------------------------------------*/

static void draw_subckt(subckt_t *ckt, subckt_t *last, int startpage)
{
    cell_t *cp;
    int j;

    if (ckt->flag == -1) return;	/* Already done, or recursive */
    ckt->flag = -1;
    for (j = 0; j < ckt->nx; j++)
	if (ckt->x[j].xp != NULL) draw_subckt(ckt->x[j].xp, last, startpage);

    cp = new_cell(ckt, (char *)ckt->name, ckt->ndefn, ckt->defn);
    cp->symbol = asg_make_symbol(cp->name, cp->npins, cp->pins);

    if (ckt == last) asg_goto_page(startpage);
    else asg_new_page(0, startpage);
    fprintf(stderr, "Subcircuit %s:\n", cp->name);
    asg_clear();
    add_devices(ckt);
    asg_route_page();
    asg_finish_subckt(cp->symbol, cp->npins, cp->pins);
}

/* True if any subcircuit in the list, or the top level, calls "ckt" */

static int is_called(subckt_t *ckt, list_t *subckts)
{
    subckt_t **cktpp;
    int i, j;

    list_iterate(subckts, i, cktpp) {
	for (j = 0; j < (*cktpp)->nx; j++)
	    if ((*cktpp)->x[j].xp == ckt) return 1;
    }
    return 0;
}

/* Number of subcircuits used by "ckt", itself included, that have not	*/
/* already been counted.						*/

static int count_cells(subckt_t *ckt)
{
    int j, n = 1;

    if (ckt->flag == -2) return 0;
    ckt->flag = -2;
    for (j = 0; j < ckt->nx; j++)
	if (ckt->x[j].xp != NULL) n += count_cells(ckt->x[j].xp);
    return n;
}

/* Calls to a subcircuit which is defined later in the file have not	*/
/* been linked to it by the parser.					*/

static void link_calls(subckt_t *ckt, list_t *subckts)
{
    subckt_t **cktpp;
    int i, j;

    for (j = 0; j < ckt->nx; j++) {
	if (ckt->x[j].xp != NULL) continue;
	list_iterate(subckts, i, cktpp) {
	    if (!strcmp((char *)(*cktpp)->name, ckt->x[j].rest->str))
		ckt->x[j].xp = *cktpp;
	}
    }
}

void generate_asg(spice_t *spice)
{
    subckt_t **cktpp, *last = NULL;
    list_t subckts;
    int i, j, n, startpage, most = 0;
    subckt_t **cktpp2;

    asg_open_library();
    startpage = asg_new_page(1, -1);
    subckts = spice_list_subckt(spice->ckt);
    link_calls(spice->ckt, &subckts);
    list_iterate(&subckts, i, cktpp) {
	link_calls(*cktpp, &subckts);
    }

    /* If there is nothing at the top level, then show a subcircuit	*/
    /* that is not used by any other one in its place.  If there are	*/
    /* several, take the one with the most below it.			*/
    if (is_empty(spice->ckt)) {
	list_iterate(&subckts, i, cktpp) {
	    if (is_called(*cktpp, &subckts)) continue;
	    list_iterate(&subckts, j, cktpp2) {
		(*cktpp2)->flag = 0;
	    }
	    n = count_cells(*cktpp);
	    if (n > most) {
		most = n;
		last = *cktpp;
	    }
	}
    }
    list_iterate(&subckts, i, cktpp) {
	draw_subckt(*cktpp, last, startpage);
    }

    asg_goto_page(startpage);
    if (!is_empty(spice->ckt)) {
	asg_clear();
	add_devices(spice->ckt);
	asg_route_page();
    }
    else if (last == NULL)
	fprintf(stderr, "No devices found in the SPICE file.\n");
    free_cells();
    asg_close_library();
}

/*--------------------------------------------------------------*/
/* Top-level call used in xcircuit (files.c) to read in a SPICE */
/* file.							*/
/*--------------------------------------------------------------*/

/* Copy the file without its .control blocks, which hold ngspice	*/
/* commands that would otherwise be taken for devices.  The parser does	*/
/* not know about diodes and bipolar transistors, so "D1" and "Q1" are	*/
/* passed to it as the subcircuit calls "x~D1" and "x~Q1".		*/

static FILE *read_deck(FILE *fp)
{
    FILE *ft = tmpfile();
    char line[1024], *p;
    int newline = 1, skip = 0, start = 0, first = 1, endskip;

    if (ft == NULL) return NULL;
    while (fgets(line, sizeof(line), fp) != NULL) {
	endskip = 0;
	if (newline) {
	    for (p = line; isspace(*p); p++);
	    start = !first;	/* The first line is a title */
	    first = 0;
	    if (!strncasecmp(p, ".control", 8)) skip = 1;
	    else if (!strncasecmp(p, ".endc", 5)) endskip = 1;
	}
	newline = (strchr(line, '\n') != NULL);
	if (!skip && !endskip) {
	    if (start && (*p != 0) && (strchr("dqDQ", *p) != NULL))
		fputs("x~", ft);
	    fputs(line, ft);
	    if (start && isalpha(*p) &&
			(strchr("mcrlvixdqMCRLVIXDQ", *p) == NULL))
		fprintf(stderr, "SPICE import: ignored %s", line);
	}
	start = 0;
	if (endskip) skip = 0;
    }
    rewind(ft);
    return ft;
}

int ReadSpice(FILE *fp)
{
   FILE *ft;
   scanner_t scan;
   spice_t *spice;

   asg_clear();
   scanner_init(&scan);
   ft = read_deck(fp);
   scanner_input_newfp(&scan, (ft != NULL) ? ft : fp);
   spice = spice_new(&scan);
   generate_asg(spice);
   spice_release(spice);
   if (ft != NULL) fclose(ft);
   return 0;
}

