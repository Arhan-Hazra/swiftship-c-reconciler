SwiftShip Logistics - Customer Handover Guide

Prepared for: VP of Operations, SwiftShip Logistics (FILL IN NAME)
Prepared by: Forward Deployed Engineering Team
Date: (FILL IN DATE)


1. What Is Happening Today (The Problem)

SwiftShip Logistics is losing about 18,963.82 dollars every month. This happens because three computer systems do not talk to each other:
1. Your order system (what was promised to the customer)
2. Your shipping carriers (where the package actually is)
3. Your billing system (what the carrier charged you)

Our new tool reads all three lists together, finds every mistake, and tells you the exact dollar amount at risk.


2. Where the Money Is Going

From our latest check of 55 orders, 173 shipping updates, and 58 bills, we found 28 problems totaling 18,963.82 dollars at risk:

1. Cancelled Orders Still Delivered and Unknown Bills
Some orders were cancelled in your system, but the carrier still delivered them. Other bills arrived for orders that do not exist in your system. For example, order ORD-1012 was cancelled, yet FedEx still delivered it, putting 5,196.59 dollars at risk.

2. Late Deliveries (SLA Breaches)
Some packages arrived after the promised date, or are still missing past their deadline. For example, order ORD-1039 is an Enterprise order that is 118 hours late, putting 1,244.53 dollars at risk.

3. Overcharges on Carrier Bills
Carriers sometimes charge more than the agreed price, charge twice, or bill for cancelled orders. For example, invoice INV-5006 billed 1,252.41 dollars when the agreed price was 802.47 dollars.


3. How to Use the Dashboard (Step by Step)

You do not need to know any coding to use this tool. Open the dashboard link in your web browser and follow these steps:

Step 1: Check the 4 Big Numbers at the Top
Look at Total Dollars at Risk, Late Delivery Rate, Overcharges Found, and Quarantined Records.

Step 2: Filter the List
Use the drop-down boxes to look at one carrier (like FedEx or UPS), one customer type (Enterprise or Standard), or one problem type.

Step 3: Click Any Row to See the Full Story
Click any order in the table. On the right side, you will see the Order, the Shipping Updates, and the Bill side by side.

Step 4: Take Action (Approve, Resolve, or Escalate)
Right inside the box, click one of three buttons:
1. Approve Dispute (when a carrier overcharged you)
2. Mark Resolved (when the problem is fixed)
3. Escalate (when a manager needs to step in)
Every click is saved in the Operations Audit Log at the bottom so your team has a clear record.

Step 5: Copy and Send the Ready-Made Emails
Scroll down to the Carrier Dispute Notice and Customer Update Email boxes. Click the Copy Email button. The button will say Copied!, and you can paste the email straight into Gmail or Outlook. Every order number and dollar amount is double-checked automatically so there are no typos.

Step 6: Fix Broken Records in the Quarantine Queue
If a line from a carrier has a broken date or missing number, the tool does not throw it away. It puts it in the Quarantine Queue with a note explaining what is wrong. You can type the fix right in the box and click Replay to clear it.


4. Day 1 vs. Next 30 Days Plan

What Works Today (Day 1):
1. The tool checks all orders, shipping updates, and bills safely without duplicating anything.
2. Your team can inspect problems, copy ready-made emails, and log decisions in the dashboard.

What Needs Your IT Team (Weeks 2 to 4):
1. Week 2: Connect your live order system so new orders flow in automatically every day. (FILL IN IT OWNER)
2. Week 3: Pause carrier payments automatically whenever an overcharge is found. (FILL IN BILLING OWNER)
3. Week 4: Send automatic alerts when a package has no shipping update for more than 48 hours.


5. What to Do If Something Goes Wrong (Simple Runbook)

If a carrier feed stops working:
Wait for the carrier to send the file again, then run the tool again. It will never create duplicate records.

If the Quarantine Queue gets full:
Read the plain-English reason next to each broken line, fix the date or amount in the box, and click Replay.


6. Goals for the Next 30 Days

1. Cut Total Dollars at Risk from 18,963.82 dollars down to under 5,000 dollars.
2. Keep Late Deliveries under 5 percent.
3. Dispute over 90 percent of carrier overcharges within 5 days.
4. Fix all quarantined records within 24 hours.
