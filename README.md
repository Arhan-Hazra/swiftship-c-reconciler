# SwiftShip Logistics — Two-Pass Reconciliation Engine

A zero-dependency, pure C reconciliation engine (`reconcile.c`) and static operations dashboard (`index.html`) that connects ERP orders, carrier tracking webhooks, and billing invoices from `data.txt` to surface financial exposure, quarantine malformed records, and generate grounded customer/carrier communications.

---

## Architecture & Flow

1. **Pass 1 — Parse, Normalize, Quarantine & Dedupe (`run_pass1`)**
   - Reads `data.txt` line by line by tag (`ORDER|`, `TRACK|`, `INV|`).
   - Normalizes mixed date formats to UTC epoch seconds and multi-currency amounts (`USD`, `EUR`, `GBP`, `CAD`) to integer USD cents.
   - **Quarantine, never drop:** Malformed lines, bad dates/currencies, or wrong field counts are written to `quarantine.txt` with line numbers and exact reasons.
   - Deduplicates by primary key (`order_id`, `event_id`, `invoice_id`) so running `./reconcile` multiple times is idempotent.

2. **Pass 2 — Reconcile & Size Exposure (`run_pass2`)**
   - **Orphan or Conflict (`ORPHAN_OR_CONFLICT`):** Cancelled ERP orders that show `Delivered` in tracking, or tracking/invoice records with no matching ERP order.
   - **SLA Breach (`SLA_BREACH`):** Delivered after promised window or still undelivered past deadline (flagged `Enterprise` vs. `Standard`).
   - **Billing Overcharge (`BILLING_OVERCHARGE`):** Invoice above contracted rate beyond `$5.00` tolerance, billed on a cancelled order, or duplicate invoice.
   - **Stalled Shipment (`STALLED_SHIPMENT`):** In-transit shipments with no tracking update for `>48h`.
   - Aggregates total `$` at risk, breakdowns by exception type and carrier, and ranks exceptions by dollar impact.

3. **Dynamic Output Generation**
   - **`outputs/emails.txt` (`write_emails_and_verify`):** Generates the Top 3 root causes, a Carrier Dispute Notice, and a Customer Update email, then runs a deterministic C grounding check verifying every order ID and dollar figure against in-memory structs (`[GROUNDING CHECK] PASSED`).
   - **`dashboard_data.json` (`write_dashboard_json`):** Exports KPIs, exception/carrier breakdowns, side-by-side records, quarantined items, and ready-to-send emails for `index.html`.

---

## Build & Run

```bash
# 1. Compile
gcc -O2 -Wall -Wextra reconcile.c -o reconcile

# 2. Run twice to verify idempotency (identical counts, zero duplicates)
./reconcile && ./reconcile
```

Expected output:
```text
[PASS 1] Orders: 55 | Tracks: 173 | Invoices: 58 | Quarantined: 4
[PASS 2] Exceptions: 28 | Total $ at Risk: $18,963.82
[GROUNDING CHECK] PASSED (outputs/emails.txt verified against structs)
[EXPORT] Wrote quarantine.txt, outputs/emails.txt, dashboard_data.json
```

---

## Live Dashboard (`index.html`)

Serve the repository over HTTP (required for `fetch('dashboard_data.json')`):

```bash
npx serve -l 8080
# or: python3 -m http.server 8080
```

Open `http://localhost:8080` to use:
- **KPIs & Charts:** Total `$` at risk, SLA breach rate, overcharges found, quarantined records, and breakdowns by type and carrier.
- **Filters & Side-by-Side Inspector:** Filter by carrier, tier, or exception type; click any row to inspect ERP, tracking, and invoice records together.
- **Operations Audit Log:** Click **Approve Dispute**, **Mark Resolved**, or **Escalate** to log actions to `localStorage`.
- **Quarantine Queue (Edit & Replay):** Fix malformed records inline and replay them live.
- **One-Click Copy Email:** View the generated **Carrier Dispute Notice** and **Customer Update Email** and click **Copy Email** (`navigator.clipboard.writeText`, changing to `Copied!`).

### Deploy to Vercel
Push this repository (including `index.html` and `dashboard_data.json`) to GitHub and import it in **Vercel** with Framework Preset **Other** and output directory `.` (zero login or API keys required).
