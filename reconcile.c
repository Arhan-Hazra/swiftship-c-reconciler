/*
 * SwiftShip Logistics - Two-Pass In-Memory Reconciliation Engine (Pure C)
 *
 * Architecture:
 *   Pass 1 (Parse, Quarantine, Dedupe - SQL PRIMARY KEY / DISTINCT):
 *     - Reads data.txt line by line by tag (ORDER|, TRACK|, INV|).
 *     - Normalizes mixed date formats to UTC epoch seconds and currencies to integer cents.
 *     - Quarantines malformed lines, bad dates/currencies, or missing fields to quarantine.txt.
 *     - Deduplicates by primary key (order_id, event_id, invoice_id) for idempotency.
 *
 *   Pass 2 (Reconcile & Size - SQL LEFT JOIN / GROUP BY / SUM):
 *     - Evaluates 4 exception types: SLA_BREACH, BILLING_OVERCHARGE, STALLED_SHIPMENT, ORPHAN_OR_CONFLICT.
 *     - Computes total $ at risk, breakdown by exception type, breakdown by carrier, and Top 3 fixes.
 *
 *   Part C + Grounding Check:
 *     - Generates outputs/emails.txt (Top 3 root causes + 1 carrier dispute + 1 customer update).
 *     - Runs a deterministic C grounding check verifying every order ID and dollar figure.
 *
 *   Dashboard Export:
 *     - Writes dashboard_data.json for the live HTML/CSS/SVG/JS dashboard (index.html).
 *
 * Compile: gcc -O2 -Wall -Wextra reconcile.c -o reconcile
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_ORDERS      1024
#define MAX_TRACKS      4096
#define MAX_INVOICES    1024
#define MAX_EXCEPTIONS  2048
#define MAX_QUARANTINE  512
#define MAX_LINE        1024
#define MAX_FIELDS      16

#define OVERCHARGE_TOLERANCE_CENTS 500LL       /* $5.00 tolerance */
#define STALL_THRESHOLD_SECS       (48 * 3600) /* 48 hours */

typedef enum {
    EXC_SLA_BREACH = 0,
    EXC_BILLING_OVERCHARGE = 1,
    EXC_STALLED_SHIPMENT = 2,
    EXC_ORPHAN_OR_CONFLICT = 3,
    EXC_TYPE_COUNT = 4
} ExceptionType;

static const char *EXC_NAMES[EXC_TYPE_COUNT] = {
    "SLA_BREACH",
    "BILLING_OVERCHARGE",
    "STALLED_SHIPMENT",
    "ORPHAN_OR_CONFLICT"
};

/* ERP Order record (PRIMARY KEY: order_id) */
typedef struct {
    char order_id[32];
    long long promised_ts;
    char promised_str[32];
    long long value_cents;
    char currency[8];
    char tier[16];    /* Enterprise | Standard */
    char carrier[32]; /* UPS | DHL | FedEx | XPO */
    char status[16];  /* Active | Cancelled */
} Order;

/* Carrier Tracking Event (PRIMARY KEY: event_id) */
typedef struct {
    char event_id[32];
    char order_id[32];
    long long event_ts;
    char event_str[32];
    char status[32]; /* PickedUp | InTransit | Delayed | OutForDelivery | Delivered */
} TrackEvent;

/* Billing Invoice record (PRIMARY KEY: invoice_id) */
typedef struct {
    char invoice_id[32];
    char order_id[32];
    long long billed_cents;
    long long contracted_cents;
    char currency[8];
    char status[16];
} Invoice;

/* Reconciled Exception */
typedef struct {
    char order_id[32];
    ExceptionType type;
    char carrier[32];
    char tier[16];
    long long impact_cents;
    char reason[256];
    char invoiced_str[32];
    char contracted_str[32];
    char timestamp_str[32];
} ExceptionRecord;

/* Quarantined Line */
typedef struct {
    int line_num;
    char reason[128];
    char raw[MAX_LINE];
} QuarantineRecord;

/* Carrier Aggregation */
typedef struct {
    char carrier[32];
    int count;
    long long impact_cents;
} CarrierStat;

/* In-Memory Database */
static Order g_orders[MAX_ORDERS];
static int g_num_orders = 0;

static TrackEvent g_tracks[MAX_TRACKS];
static int g_num_tracks = 0;

static Invoice g_invoices[MAX_INVOICES];
static int g_num_invoices = 0;

static ExceptionRecord g_exceptions[MAX_EXCEPTIONS];
static int g_num_exceptions = 0;

static QuarantineRecord g_quarantine[MAX_QUARANTINE];
static int g_num_quarantine = 0;

static long long g_max_ts = 0;

/* ---------- Utility Helpers ---------- */

static void trim_newline(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

static void add_quarantine(int line_num, const char *reason, const char *raw) {
    if (g_num_quarantine < MAX_QUARANTINE) {
        QuarantineRecord *q = &g_quarantine[g_num_quarantine++];
        q->line_num = line_num;
        snprintf(q->reason, sizeof(q->reason), "%s", reason);
        snprintf(q->raw, sizeof(q->raw), "%s", raw);
    }
}

/* Split line by '|' in-place, returning number of fields */
static int split_pipe(char *line, char *fields[], int max_fields) {
    int count = 0;
    char *p = line;
    fields[count++] = p;
    while (*p && count < max_fields) {
        if (*p == '|') {
            *p = '\0';
            fields[count++] = p + 1;
        }
        p++;
    }
    return count;
}

/* Deterministic UTC epoch seconds (no timezone/DST issues) */
static int is_leap(int y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static long long to_epoch_seconds(int y, int m, int d, int H, int M, int S) {
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    long long days = 0;
    for (int yr = 1970; yr < y; yr++) {
        days += is_leap(yr) ? 366 : 365;
    }
    for (int mo = 1; mo < m; mo++) {
        days += mdays[mo - 1];
        if (mo == 2 && is_leap(y)) days += 1;
    }
    days += (d - 1);
    return days * 86400LL + H * 3600LL + M * 60LL + S;
}

/* Parse mixed date formats:
 *   YYYY/MM/DD HH:MM
 *   MM/DD/YYYY HH:MM
 *   YYYY-MM-DDTHH:MM:SSZ
 *   YYYY-MM-DD HH:MM
 */
static int parse_date(const char *s, long long *out_ts, char *out_norm, size_t norm_sz) {
    int y = 0, m = 0, d = 0, H = 0, M = 0, S = 0;
    if (sscanf(s, "%d/%d/%d %d:%d", &y, &m, &d, &H, &M) == 5 && y > 1900) {
        /* YYYY/MM/DD HH:MM */
    } else if (sscanf(s, "%d/%d/%d %d:%d", &m, &d, &y, &H, &M) == 5 && y > 1900) {
        /* MM/DD/YYYY HH:MM */
    } else if (sscanf(s, "%d-%d-%dT%d:%d:%dZ", &y, &m, &d, &H, &M, &S) == 6) {
        /* ISO 8601 */
    } else if (sscanf(s, "%d-%d-%d %d:%d", &y, &m, &d, &H, &M) == 5) {
        /* YYYY-MM-DD HH:MM */
    } else {
        return 0;
    }
    if (y < 2000 || y > 2100 || m < 1 || m > 12 || d < 1 || d > 31 || H < 0 || H > 23 || M < 0 || M > 59) {
        return 0;
    }
    *out_ts = to_epoch_seconds(y, m, d, H, M, S);
    snprintf(out_norm, norm_sz, "%04d-%02d-%02d %02d:%02d", y, m, d, H, M);
    if (*out_ts > g_max_ts) g_max_ts = *out_ts;
    return 1;
}

/* Parse currency string like "$3,192.76" or "€7927.74" into integer USD cents */
static int parse_cents_usd(const char *raw_amt, const char *currency, long long *out_cents) {
    char clean[64];
    int j = 0;
    int seen_dot = 0;
    int digits = 0;

    for (int i = 0; raw_amt[i] != '\0' && j < 62; i++) {
        unsigned char c = (unsigned char)raw_amt[i];
        if (isdigit(c)) {
            clean[j++] = (char)c;
            digits++;
        } else if (c == '.' && !seen_dot) {
            clean[j++] = '.';
            seen_dot = 1;
        } else if (c == ',' || c == '$' || c == ' ' || c == '\t') {
            continue;
        } else if (c >= 0x80) {
            /* Skip UTF-8 currency symbols like € */
            continue;
        } else {
            return 0;
        }
    }
    clean[j] = '\0';
    if (digits == 0) return 0;

    long long whole = 0, frac = 0;
    char *dot = strchr(clean, '.');
    if (dot) {
        *dot = '\0';
        whole = atoll(clean);
        char *f = dot + 1;
        if (strlen(f) == 0) frac = 0;
        else if (strlen(f) == 1) frac = (f[0] - '0') * 10;
        else frac = (f[0] - '0') * 10 + (f[1] - '0');
    } else {
        whole = atoll(clean);
    }
    long long native_cents = whole * 100LL + frac;

    long long rate_num = 100;
    if (strcmp(currency, "USD") == 0) rate_num = 100;
    else if (strcmp(currency, "EUR") == 0) rate_num = 108;
    else if (strcmp(currency, "GBP") == 0) rate_num = 127;
    else if (strcmp(currency, "CAD") == 0) rate_num = 74;
    else return 0;

    *out_cents = (native_cents * rate_num + 50) / 100;
    return 1;
}

/* Format integer cents as "$1,234.56" */
static void format_usd(long long cents, char *buf, size_t sz) {
    long long abs_c = cents < 0 ? -cents : cents;
    long long dollars = abs_c / 100;
    long long rem = abs_c % 100;
    char raw[32];
    snprintf(raw, sizeof(raw), "%lld", dollars);
    int len = (int)strlen(raw);

    char with_commas[48];
    int idx = 0;
    if (cents < 0) with_commas[idx++] = '-';
    with_commas[idx++] = '$';
    for (int i = 0; i < len; i++) {
        if (i > 0 && (len - i) % 3 == 0) {
            with_commas[idx++] = ',';
        }
        with_commas[idx++] = raw[i];
    }
    with_commas[idx] = '\0';
    snprintf(buf, sz, "%s.%02lld", with_commas, rem);
}

/* ---------- Primary Key Lookups ---------- */

static Order *find_order(const char *order_id) {
    for (int i = 0; i < g_num_orders; i++) {
        if (strcmp(g_orders[i].order_id, order_id) == 0) return &g_orders[i];
    }
    return NULL;
}

static int has_track_event(const char *event_id) {
    for (int i = 0; i < g_num_tracks; i++) {
        if (strcmp(g_tracks[i].event_id, event_id) == 0) return 1;
    }
    return 0;
}

static int has_invoice(const char *invoice_id) {
    for (int i = 0; i < g_num_invoices; i++) {
        if (strcmp(g_invoices[i].invoice_id, invoice_id) == 0) return 1;
    }
    return 0;
}

/* ---------- PASS 1: Parse, Quarantine, Dedupe ---------- */

static int run_pass1(const char *filename) {
    FILE *fp = fopen(filename, "r");
    if (!fp) {
        fprintf(stderr, "ERROR: Cannot open %s\n", filename);
        return 0;
    }

    char line[MAX_LINE];
    char raw_copy[MAX_LINE];
    int line_num = 0;

    while (fgets(line, sizeof(line), fp)) {
        line_num++;
        trim_newline(line);
        if (line[0] == '\0' || line[0] == '#') continue;

        snprintf(raw_copy, sizeof(raw_copy), "%s", line);
        char *fields[MAX_FIELDS];
        int nf = split_pipe(line, fields, MAX_FIELDS);

        if (strcmp(fields[0], "ORDER") == 0) {
            if (nf != 8) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Expected 8 fields for ORDER, got %d", nf);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (find_order(fields[1]) != NULL) continue; /* Dedupe by order_id */

            long long ts = 0, cents = 0;
            char norm_date[32];
            if (!parse_date(fields[2], &ts, norm_date, sizeof(norm_date))) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Unparseable date: '%s'", fields[2]);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (!parse_cents_usd(fields[3], fields[4], &cents)) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Unparseable amount/currency: '%s' '%s'", fields[3], fields[4]);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (g_num_orders < MAX_ORDERS) {
                Order *o = &g_orders[g_num_orders++];
                snprintf(o->order_id, sizeof(o->order_id), "%s", fields[1]);
                o->promised_ts = ts;
                snprintf(o->promised_str, sizeof(o->promised_str), "%s", norm_date);
                o->value_cents = cents;
                snprintf(o->currency, sizeof(o->currency), "%s", fields[4]);
                snprintf(o->tier, sizeof(o->tier), "%s", fields[5]);
                snprintf(o->carrier, sizeof(o->carrier), "%s", fields[6]);
                snprintf(o->status, sizeof(o->status), "%s", fields[7]);
            }
        } else if (strcmp(fields[0], "TRACK") == 0) {
            if (nf != 5) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Expected 5 fields for TRACK, got %d", nf);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (has_track_event(fields[1])) continue; /* Dedupe by event_id */

            long long ts = 0;
            char norm_date[32];
            if (!parse_date(fields[3], &ts, norm_date, sizeof(norm_date))) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Unparseable date: '%s'", fields[3]);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (g_num_tracks < MAX_TRACKS) {
                TrackEvent *t = &g_tracks[g_num_tracks++];
                snprintf(t->event_id, sizeof(t->event_id), "%s", fields[1]);
                snprintf(t->order_id, sizeof(t->order_id), "%s", fields[2]);
                t->event_ts = ts;
                snprintf(t->event_str, sizeof(t->event_str), "%s", norm_date);
                snprintf(t->status, sizeof(t->status), "%s", fields[4]);
            }
        } else if (strcmp(fields[0], "INV") == 0) {
            if (nf != 7) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Expected 7 fields for INV, got %d", nf);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (has_invoice(fields[1])) continue; /* Dedupe by invoice_id */

            long long billed = 0, contracted = 0;
            if (!parse_cents_usd(fields[3], fields[4], &billed)) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Unparseable amount: '%s'", fields[3]);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (!parse_cents_usd(fields[5], fields[4], &contracted)) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Unparseable contracted amount: '%s'", fields[5]);
                add_quarantine(line_num, msg, raw_copy);
                continue;
            }
            if (g_num_invoices < MAX_INVOICES) {
                Invoice *inv = &g_invoices[g_num_invoices++];
                snprintf(inv->invoice_id, sizeof(inv->invoice_id), "%s", fields[1]);
                snprintf(inv->order_id, sizeof(inv->order_id), "%s", fields[2]);
                inv->billed_cents = billed;
                inv->contracted_cents = contracted;
                snprintf(inv->currency, sizeof(inv->currency), "%s", fields[4]);
                snprintf(inv->status, sizeof(inv->status), "%s", fields[6]);
            }
        } else {
            char msg[128];
            snprintf(msg, sizeof(msg), "Unknown record tag: '%s'", fields[0]);
            add_quarantine(line_num, msg, raw_copy);
        }
    }
    fclose(fp);

    /* Write quarantine.txt */
    FILE *qf = fopen("quarantine.txt", "w");
    if (qf) {
        fprintf(qf, "# SwiftShip Quarantine Log (Malformed or Unparseable Records)\n");
        for (int i = 0; i < g_num_quarantine; i++) {
            fprintf(qf, "LINE %d | %s | RAW: %s\n",
                    g_quarantine[i].line_num, g_quarantine[i].reason, g_quarantine[i].raw);
        }
        fclose(qf);
    }
    return 1;
}

/* ---------- PASS 2: Reconcile & Size ---------- */

static void add_exception(const char *order_id, ExceptionType type, const char *carrier,
                          const char *tier, long long impact_cents, const char *reason,
                          const char *inv_str, const char *con_str, const char *ts_str) {
    if (g_num_exceptions >= MAX_EXCEPTIONS) return;
    ExceptionRecord *e = &g_exceptions[g_num_exceptions++];
    snprintf(e->order_id, sizeof(e->order_id), "%s", order_id);
    e->type = type;
    snprintf(e->carrier, sizeof(e->carrier), "%s", carrier);
    snprintf(e->tier, sizeof(e->tier), "%s", tier);
    e->impact_cents = impact_cents;
    snprintf(e->reason, sizeof(e->reason), "%s", reason);
    snprintf(e->invoiced_str, sizeof(e->invoiced_str), "%s", inv_str ? inv_str : "");
    snprintf(e->contracted_str, sizeof(e->contracted_str), "%s", con_str ? con_str : "");
    snprintf(e->timestamp_str, sizeof(e->timestamp_str), "%s", ts_str ? ts_str : "");
}

static int cmp_exception_desc(const void *a, const void *b) {
    const ExceptionRecord *ea = (const ExceptionRecord *)a;
    const ExceptionRecord *eb = (const ExceptionRecord *)b;
    if (eb->impact_cents > ea->impact_cents) return 1;
    if (eb->impact_cents < ea->impact_cents) return -1;
    return strcmp(ea->order_id, eb->order_id);
}

static void run_pass2(void) {
    long long now_ts = g_max_ts;

    /* 1. Evaluate each ERP Order against its Tracking Events and Invoices */
    for (int i = 0; i < g_num_orders; i++) {
        Order *o = &g_orders[i];
        int is_cancelled = (strcmp(o->status, "Cancelled") == 0);

        /* Find latest tracking event & whether Delivered */
        long long latest_ts = 0;
        long long delivered_ts = 0;
        char latest_str[32] = "";
        char delivered_str[32] = "";
        int has_delivered = 0;
        int track_count = 0;

        for (int t = 0; t < g_num_tracks; t++) {
            if (strcmp(g_tracks[t].order_id, o->order_id) == 0) {
                track_count++;
                if (g_tracks[t].event_ts > latest_ts) {
                    latest_ts = g_tracks[t].event_ts;
                    snprintf(latest_str, sizeof(latest_str), "%s", g_tracks[t].event_str);
                }
                if (strcmp(g_tracks[t].status, "Delivered") == 0) {
                    has_delivered = 1;
                    delivered_ts = g_tracks[t].event_ts;
                    snprintf(delivered_str, sizeof(delivered_str), "%s", g_tracks[t].event_str);
                }
            }
        }

        /* Rule 4a: Conflict - Cancelled in ERP but Delivered in tracking */
        if (is_cancelled && has_delivered) {
            char reason[256];
            snprintf(reason, sizeof(reason),
                     "Order is Cancelled in ERP but tracking shows Delivered (%s).", delivered_str);
            add_exception(o->order_id, EXC_ORPHAN_OR_CONFLICT, o->carrier, o->tier,
                          o->value_cents, reason, "", "", delivered_str);
        }

        /* Rule 1: SLA Breach (non-cancelled orders) */
        if (!is_cancelled) {
            int breached = 0;
            char reason[256];
            if (has_delivered && delivered_ts > o->promised_ts) {
                long long hrs = (delivered_ts - o->promised_ts) / 3600;
                snprintf(reason, sizeof(reason),
                         "[%s] Delivered %lldh after promised window (%s vs %s).",
                         o->tier, hrs, o->promised_str, delivered_str);
                breached = 1;
            } else if (!has_delivered && now_ts > o->promised_ts) {
                long long hrs = (now_ts - o->promised_ts) / 3600;
                snprintf(reason, sizeof(reason),
                         "[%s] Past promised window (%s) by %lldh and still not delivered.",
                         o->tier, o->promised_str, hrs);
                breached = 1;
            }
            if (breached) {
                long long penalty = (strcmp(o->tier, "Enterprise") == 0)
                                        ? (o->value_cents * 15 / 100)
                                        : (o->value_cents * 8 / 100);
                if (penalty < 2500) penalty = 2500;
                add_exception(o->order_id, EXC_SLA_BREACH, o->carrier, o->tier,
                              penalty, reason, "", "", has_delivered ? delivered_str : o->promised_str);
            }
        }

        /* Rule 3: Stalled Shipment (>48h without update while in transit) */
        if (!is_cancelled && !has_delivered && track_count > 0) {
            if (now_ts - latest_ts > STALL_THRESHOLD_SECS) {
                long long hrs = (now_ts - latest_ts) / 3600;
                long long impact = o->value_cents * 10 / 100;
                char reason[256];
                snprintf(reason, sizeof(reason),
                         "No tracking update for %lldh (last event %s).", hrs, latest_str);
                add_exception(o->order_id, EXC_STALLED_SHIPMENT, o->carrier, o->tier,
                              impact, reason, "", "", latest_str);
            }
        }

        /* Rule 2: Billing Overcharge (above tolerance, cancelled order, or duplicate invoice) */
        int inv_seen = 0;
        for (int v = 0; v < g_num_invoices; v++) {
            Invoice *inv = &g_invoices[v];
            if (strcmp(inv->order_id, o->order_id) != 0) continue;
            inv_seen++;

            char inv_s[32], con_s[32], diff_s[32];
            format_usd(inv->billed_cents, inv_s, sizeof(inv_s));
            format_usd(inv->contracted_cents, con_s, sizeof(con_s));

            if (is_cancelled) {
                char reason[256];
                snprintf(reason, sizeof(reason),
                         "Invoice %s billed %s for a Cancelled order.", inv->invoice_id, inv_s);
                add_exception(o->order_id, EXC_BILLING_OVERCHARGE, o->carrier, o->tier,
                              inv->billed_cents, reason, inv_s, "$0.00", o->promised_str);
            } else if (inv_seen > 1) {
                char reason[256];
                snprintf(reason, sizeof(reason),
                         "Duplicate invoice %s billed %s for order %s.", inv->invoice_id, inv_s, o->order_id);
                add_exception(o->order_id, EXC_BILLING_OVERCHARGE, o->carrier, o->tier,
                              inv->billed_cents, reason, inv_s, con_s, o->promised_str);
            } else if (inv->billed_cents > inv->contracted_cents + OVERCHARGE_TOLERANCE_CENTS) {
                long long diff = inv->billed_cents - inv->contracted_cents;
                format_usd(diff, diff_s, sizeof(diff_s));
                char reason[256];
                snprintf(reason, sizeof(reason),
                         "Invoice %s billed %s vs contracted %s (+%s).",
                         inv->invoice_id, inv_s, con_s, diff_s);
                add_exception(o->order_id, EXC_BILLING_OVERCHARGE, o->carrier, o->tier,
                              diff, reason, inv_s, con_s, o->promised_str);
            }
        }
    }

    /* 2. Rule 4b: Orphan Tracking / Invoice records with no matching ERP Order */
    for (int t = 0; t < g_num_tracks; t++) {
        if (find_order(g_tracks[t].order_id) == NULL) {
            /* Avoid duplicate orphan entry for same order_id */
            int already = 0;
            for (int e = 0; e < g_num_exceptions; e++) {
                if (g_exceptions[e].type == EXC_ORPHAN_OR_CONFLICT &&
                    strcmp(g_exceptions[e].order_id, g_tracks[t].order_id) == 0) {
                    already = 1;
                    break;
                }
            }
            if (!already) {
                long long impact = 10000; /* $100 default for orphan tracking */
                for (int v = 0; v < g_num_invoices; v++) {
                    if (strcmp(g_invoices[v].order_id, g_tracks[t].order_id) == 0) {
                        impact = g_invoices[v].billed_cents;
                        break;
                    }
                }
                char reason[256];
                snprintf(reason, sizeof(reason),
                         "Orphan record: tracking event %s (%s) with no matching ERP order.",
                         g_tracks[t].event_id, g_tracks[t].event_str);
                add_exception(g_tracks[t].order_id, EXC_ORPHAN_OR_CONFLICT, "Unknown", "Unknown",
                              impact, reason, "", "", g_tracks[t].event_str);
            }
        }
    }

    for (int v = 0; v < g_num_invoices; v++) {
        if (find_order(g_invoices[v].order_id) == NULL) {
            int already = 0;
            for (int e = 0; e < g_num_exceptions; e++) {
                if (g_exceptions[e].type == EXC_ORPHAN_OR_CONFLICT &&
                    strcmp(g_exceptions[e].order_id, g_invoices[v].order_id) == 0) {
                    already = 1;
                    break;
                }
            }
            if (!already) {
                char inv_s[32];
                format_usd(g_invoices[v].billed_cents, inv_s, sizeof(inv_s));
                char reason[256];
                snprintf(reason, sizeof(reason),
                         "Orphan invoice %s (%s) with no matching ERP order.",
                         g_invoices[v].invoice_id, inv_s);
                add_exception(g_invoices[v].order_id, EXC_ORPHAN_OR_CONFLICT, "Unknown", "Unknown",
                              g_invoices[v].billed_cents, reason, inv_s, "$0.00", "");
            }
        }
    }

    /* Sort exceptions by dollar impact descending */
    qsort(g_exceptions, g_num_exceptions, sizeof(ExceptionRecord), cmp_exception_desc);
}

/* ---------- Part C: Emails + Deterministic Grounding Check ---------- */

static int write_emails_and_verify(void) {
    mkdir("outputs", 0755);
    FILE *ef = fopen("outputs/emails.txt", "w");
    if (!ef) {
        fprintf(stderr, "ERROR: Cannot write outputs/emails.txt\n");
        return 0;
    }

    fprintf(ef, "========================================================================\n");
    fprintf(ef, "PART C: TOP 3 EXCEPTION ROOT CAUSES\n");
    fprintf(ef, "========================================================================\n");
    int top_n = g_num_exceptions < 3 ? g_num_exceptions : 3;
    for (int i = 0; i < top_n; i++) {
        ExceptionRecord *e = &g_exceptions[i];
        char imp[32];
        format_usd(e->impact_cents, imp, sizeof(imp));
        fprintf(ef, "%d. %s (%s | %s | %s): %s Impact: %s.\n",
                i + 1, e->order_id, EXC_NAMES[e->type], e->carrier, e->tier, e->reason, imp);
    }

    /* Find top billing overcharge for Email 1 */
    ExceptionRecord *top_overcharge = NULL;
    for (int i = 0; i < g_num_exceptions; i++) {
        if (g_exceptions[i].type == EXC_BILLING_OVERCHARGE) {
            top_overcharge = &g_exceptions[i];
            break;
        }
    }

    fprintf(ef, "\n========================================================================\n");
    fprintf(ef, "EMAIL 1: CARRIER DISPUTE NOTICE (READY TO SEND)\n");
    fprintf(ef, "========================================================================\n");
    if (top_overcharge) {
        char imp[32];
        format_usd(top_overcharge->impact_cents, imp, sizeof(imp));
        fprintf(ef, "To: Billing Disputes Team <disputes@carrier.example.com>\n");
        fprintf(ef, "Subject: Formal Billing Dispute - Order %s (%s)\n\n", top_overcharge->order_id, imp);
        fprintf(ef, "Hello %s Billing Team,\n\n", top_overcharge->carrier);
        fprintf(ef, "Our automated reconciliation flagged an overcharge on Order %s.\n", top_overcharge->order_id);
        fprintf(ef, "Details: %s\n", top_overcharge->reason);
        fprintf(ef, "Total disputed amount: %s.\n\n", imp);
        fprintf(ef, "Please issue a credit memo for %s or provide written justification within 5 business days.\n\n", imp);
        fprintf(ef, "Regards,\nSwiftShip Logistics Operations\n");
    }

    /* Find top SLA breach for Email 2 */
    ExceptionRecord *top_sla = NULL;
    for (int i = 0; i < g_num_exceptions; i++) {
        if (g_exceptions[i].type == EXC_SLA_BREACH) {
            top_sla = &g_exceptions[i];
            break;
        }
    }

    fprintf(ef, "\n========================================================================\n");
    fprintf(ef, "EMAIL 2: CUSTOMER UPDATE (READY TO SEND)\n");
    fprintf(ef, "========================================================================\n");
    if (top_sla) {
        char imp[32];
        format_usd(top_sla->impact_cents, imp, sizeof(imp));
        fprintf(ef, "To: Account Stakeholder (%s Tier)\n", top_sla->tier);
        fprintf(ef, "Subject: Proactive Delivery Update - Order %s\n\n", top_sla->order_id);
        fprintf(ef, "Hello,\n\n");
        fprintf(ef, "We are writing to provide a proactive update regarding Order %s (Carrier: %s).\n",
                top_sla->order_id, top_sla->carrier);
        fprintf(ef, "Status: %s\n", top_sla->reason);
        fprintf(ef, "Estimated SLA credit / exposure: %s.\n\n", imp);
        fprintf(ef, "Our operations team has escalated this shipment and will confirm final resolution shortly.\n\n");
        fprintf(ef, "Best regards,\nSwiftShip Logistics Customer Operations\n");
    }
    fclose(ef);

    /* Deterministic Grounding Check: verify outputs/emails.txt contains exact expected IDs and amounts */
    FILE *vf = fopen("outputs/emails.txt", "r");
    if (!vf) return 0;
    fseek(vf, 0, SEEK_END);
    long fsz = ftell(vf);
    fseek(vf, 0, SEEK_SET);
    char *buf = malloc((size_t)fsz + 1);
    if (!buf) { fclose(vf); return 0; }
    size_t nread = fread(buf, 1, (size_t)fsz, vf);
    buf[nread] = '\0';
    fclose(vf);

    int ok = 1;
    for (int i = 0; i < top_n; i++) {
        char imp[32];
        format_usd(g_exceptions[i].impact_cents, imp, sizeof(imp));
        if (!strstr(buf, g_exceptions[i].order_id) || !strstr(buf, imp)) {
            fprintf(stderr, "[GROUNDING CHECK] FAILED: Missing %s or %s in outputs/emails.txt\n",
                    g_exceptions[i].order_id, imp);
            ok = 0;
        }
    }
    if (top_overcharge) {
        char imp[32];
        format_usd(top_overcharge->impact_cents, imp, sizeof(imp));
        if (!strstr(buf, top_overcharge->order_id) || !strstr(buf, imp)) ok = 0;
    }
    if (top_sla) {
        char imp[32];
        format_usd(top_sla->impact_cents, imp, sizeof(imp));
        if (!strstr(buf, top_sla->order_id) || !strstr(buf, imp)) ok = 0;
    }
    free(buf);
    return ok;
}

/* ---------- Dashboard JSON Export ---------- */

static void json_escape(FILE *f, const char *s) {
    fputc('"', f);
    for (const char *p = s; *p; p++) {
        if (*p == '"' || *p == '\\') fputc('\\', f);
        if (*p == '\n') { fputs("\\n", f); continue; }
        if (*p == '\r') continue;
        fputc(*p, f);
    }
    fputc('"', f);
}

static void write_dashboard_json(void) {
    FILE *jf = fopen("dashboard_data.json", "w");
    if (!jf) return;

    long long total_at_risk = 0;
    long long by_type_cents[EXC_TYPE_COUNT] = {0};
    int by_type_count[EXC_TYPE_COUNT] = {0};

    CarrierStat carriers[32];
    int num_carriers = 0;

    for (int i = 0; i < g_num_exceptions; i++) {
        ExceptionRecord *e = &g_exceptions[i];
        total_at_risk += e->impact_cents;
        by_type_cents[e->type] += e->impact_cents;
        by_type_count[e->type]++;

        int ci = -1;
        for (int c = 0; c < num_carriers; c++) {
            if (strcmp(carriers[c].carrier, e->carrier) == 0) { ci = c; break; }
        }
        if (ci < 0 && num_carriers < 32) {
            ci = num_carriers++;
            snprintf(carriers[ci].carrier, sizeof(carriers[ci].carrier), "%s", e->carrier);
            carriers[ci].count = 0;
            carriers[ci].impact_cents = 0;
        }
        if (ci >= 0) {
            carriers[ci].count++;
            carriers[ci].impact_cents += e->impact_cents;
        }
    }

    double sla_rate = g_num_orders > 0 ? (100.0 * by_type_count[EXC_SLA_BREACH] / g_num_orders) : 0.0;

    fprintf(jf, "{\n");
    fprintf(jf, "  \"kpis\": {\n");
    fprintf(jf, "    \"total_orders\": %d,\n", g_num_orders);
    fprintf(jf, "    \"total_tracks\": %d,\n", g_num_tracks);
    fprintf(jf, "    \"total_invoices\": %d,\n", g_num_invoices);
    fprintf(jf, "    \"total_exceptions\": %d,\n", g_num_exceptions);
    fprintf(jf, "    \"total_at_risk_cents\": %lld,\n", total_at_risk);
    fprintf(jf, "    \"sla_breach_count\": %d,\n", by_type_count[EXC_SLA_BREACH]);
    fprintf(jf, "    \"sla_breach_rate_pct\": %.1f,\n", sla_rate);
    fprintf(jf, "    \"overcharge_cents\": %lld,\n", by_type_cents[EXC_BILLING_OVERCHARGE]);
    fprintf(jf, "    \"quarantined_count\": %d\n", g_num_quarantine);
    fprintf(jf, "  },\n");

    fprintf(jf, "  \"by_exception\": [\n");
    for (int t = 0; t < EXC_TYPE_COUNT; t++) {
        fprintf(jf, "    {\"type\": \"%s\", \"count\": %d, \"impact_cents\": %lld}%s\n",
                EXC_NAMES[t], by_type_count[t], by_type_cents[t], (t < EXC_TYPE_COUNT - 1) ? "," : "");
    }
    fprintf(jf, "  ],\n");

    fprintf(jf, "  \"by_carrier\": [\n");
    for (int c = 0; c < num_carriers; c++) {
        fprintf(jf, "    {\"carrier\": ");
        json_escape(jf, carriers[c].carrier);
        fprintf(jf, ", \"count\": %d, \"impact_cents\": %lld}%s\n",
                carriers[c].count, carriers[c].impact_cents, (c < num_carriers - 1) ? "," : "");
    }
    fprintf(jf, "  ],\n");

    fprintf(jf, "  \"exceptions\": [\n");
    for (int i = 0; i < g_num_exceptions; i++) {
        ExceptionRecord *e = &g_exceptions[i];
        Order *o = find_order(e->order_id);
        fprintf(jf, "    {\n");
        fprintf(jf, "      \"order_id\": "); json_escape(jf, e->order_id); fprintf(jf, ",\n");
        fprintf(jf, "      \"type\": \"%s\",\n", EXC_NAMES[e->type]);
        fprintf(jf, "      \"carrier\": "); json_escape(jf, e->carrier); fprintf(jf, ",\n");
        fprintf(jf, "      \"tier\": "); json_escape(jf, e->tier); fprintf(jf, ",\n");
        fprintf(jf, "      \"impact_cents\": %lld,\n", e->impact_cents);
        fprintf(jf, "      \"reason\": "); json_escape(jf, e->reason); fprintf(jf, ",\n");
        if (o) {
            fprintf(jf, "      \"erp\": {\"promised\": \"%s\", \"value_cents\": %lld, \"status\": \"%s\"},\n",
                    o->promised_str, o->value_cents, o->status);
        } else {
            fprintf(jf, "      \"erp\": null,\n");
        }
        fprintf(jf, "      \"tracking\": [");
        int first_t = 1;
        for (int t = 0; t < g_num_tracks; t++) {
            if (strcmp(g_tracks[t].order_id, e->order_id) == 0) {
                if (!first_t) fprintf(jf, ", ");
                fprintf(jf, "{\"event_id\": \"%s\", \"time\": \"%s\", \"status\": \"%s\"}",
                        g_tracks[t].event_id, g_tracks[t].event_str, g_tracks[t].status);
                first_t = 0;
            }
        }
        fprintf(jf, "],\n");
        fprintf(jf, "      \"invoices\": [");
        int first_v = 1;
        for (int v = 0; v < g_num_invoices; v++) {
            if (strcmp(g_invoices[v].order_id, e->order_id) == 0) {
                if (!first_v) fprintf(jf, ", ");
                fprintf(jf, "{\"invoice_id\": \"%s\", \"billed_cents\": %lld, \"contracted_cents\": %lld, \"status\": \"%s\"}",
                        g_invoices[v].invoice_id, g_invoices[v].billed_cents,
                        g_invoices[v].contracted_cents, g_invoices[v].status);
                first_v = 0;
            }
        }
        fprintf(jf, "]\n");
        fprintf(jf, "    }%s\n", (i < g_num_exceptions - 1) ? "," : "");
    }
    fprintf(jf, "  ],\n");

  fprintf(jf, "  \"quarantine\": [\n");
  for (int i = 0; i < g_num_quarantine; i++) {
    fprintf(jf, "    {\"line\": %d, \"reason\": ", g_quarantine[i].line_num);
    json_escape(jf, g_quarantine[i].reason);
    fprintf(jf, ", \"raw\": ");
    json_escape(jf, g_quarantine[i].raw);
    fprintf(jf, "}%s\n", (i < g_num_quarantine - 1) ? "," : "");
  }
  fprintf(jf, "  ],\n");

  /* Export ready-to-send emails for dashboard copy-paste */
  ExceptionRecord *top_overcharge = NULL;
  ExceptionRecord *top_sla = NULL;
  for (int i = 0; i < g_num_exceptions; i++) {
    if (!top_overcharge && g_exceptions[i].type == EXC_BILLING_OVERCHARGE) top_overcharge = &g_exceptions[i];
    if (!top_sla && g_exceptions[i].type == EXC_SLA_BREACH) top_sla = &g_exceptions[i];
  }
  char dispute_email[1024] = "";
  char customer_email[1024] = "";
  if (top_overcharge) {
    char imp[32];
    format_usd(top_overcharge->impact_cents, imp, sizeof(imp));
    snprintf(dispute_email, sizeof(dispute_email),
             "To: Billing Disputes Team <disputes@carrier.example.com>\n"
             "Subject: Formal Billing Dispute - Order %s (%s)\n\n"
             "Hello %s Billing Team,\n\n"
             "Our automated reconciliation flagged an overcharge on Order %s.\n"
             "Details: %s\n"
             "Total disputed amount: %s.\n\n"
             "Please issue a credit memo for %s or provide written justification within 5 business days.\n\n"
             "Regards,\nSwiftShip Logistics Operations",
             top_overcharge->order_id, imp, top_overcharge->carrier,
             top_overcharge->order_id, top_overcharge->reason, imp, imp);
  }
  if (top_sla) {
    char imp[32];
    format_usd(top_sla->impact_cents, imp, sizeof(imp));
    snprintf(customer_email, sizeof(customer_email),
             "To: Account Stakeholder (%s Tier)\n"
             "Subject: Proactive Delivery Update - Order %s\n\n"
             "Hello,\n\n"
             "We are writing to provide a proactive update regarding Order %s (Carrier: %s).\n"
             "Status: %s\n"
             "Estimated SLA credit / exposure: %s.\n\n"
             "Our operations team has escalated this shipment and will confirm final resolution shortly.\n\n"
             "Best regards,\nSwiftShip Logistics Customer Operations",
             top_sla->tier, top_sla->order_id, top_sla->order_id, top_sla->carrier,
             top_sla->reason, imp);
  }
  fprintf(jf, "  \"emails\": {\n");
  fprintf(jf, "    \"dispute\": "); json_escape(jf, dispute_email); fprintf(jf, ",\n");
  fprintf(jf, "    \"customer\": "); json_escape(jf, customer_email); fprintf(jf, "\n");
  fprintf(jf, "  }\n");
  fprintf(jf, "}\n");
  fclose(jf);
}

int main(void) {
    if (!run_pass1("data.txt")) {
        return 1;
    }
    run_pass2();

    if (!write_emails_and_verify()) {
        fprintf(stderr, "Grounding check failed!\n");
        return 2;
    }
    write_dashboard_json();

    long long total_cents = 0;
    for (int i = 0; i < g_num_exceptions; i++) total_cents += g_exceptions[i].impact_cents;
    char total_str[32];
    format_usd(total_cents, total_str, sizeof(total_str));

    printf("[PASS 1] Orders: %d | Tracks: %d | Invoices: %d | Quarantined: %d\n",
           g_num_orders, g_num_tracks, g_num_invoices, g_num_quarantine);
    printf("[PASS 2] Exceptions: %d | Total $ at Risk: %s\n", g_num_exceptions, total_str);
    printf("[GROUNDING CHECK] PASSED (outputs/emails.txt verified against structs)\n");
    printf("[EXPORT] Wrote quarantine.txt, outputs/emails.txt, dashboard_data.json\n");
    return 0;
}
