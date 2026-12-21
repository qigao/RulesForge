# Legal and ethical safeguards for rule decisions

**Design proposal with an executable example.** RulesForge can evaluate approved
policies against supplied evidence. It cannot determine every applicable law,
resolve every ethical disagreement or guarantee a harmless outcome. The
enforceable goal is narrower. **Only a complete, current, independently
authorized decision may cause the specific external action it covers.**

The [session test](../../core/test/engine/engine_session_test.cpp#L160) exercises the
decision logic for one illustrative report export. The surrounding controls
below are a proposed host design. They are not enabled by installing the DLL.

## Who decides what

| Owner | Responsibility | Required evidence |
|---|---|---|
| Legal and domain owners | Determine applicable jurisdictions, permissions, prohibitions, duties, exceptions and deadlines | Source provision and link, scope, effective interval, interpretation, reviewer and review date |
| Affected people and independent ethics reviewers | Identify harms from action and inaction, unequal treatment, coercion and less intrusive alternatives | Impact assessment, contested cases, accepted limits and reasons to escalate |
| Policy maintainers | Translate these decisions into bounded, testable rules | Policy revision, required input schema, rule IDs, counterexamples and independent approval |
| Host application | Establish trusted facts and control every external effect | Authenticated actor, purpose, lawful data use, destination, evidence provenance, freshness and exact proposed action |
| RulesForge | Compute findings in a fresh session for one proposal and policy revision | Matched controls and reasons with no authority to deliver |
| Independent reviewer | Examine uncertain or consequential cases, hear objections and correct evidence | Named decision maker, rationale, expiry and route to challenge |

An operator cannot convert an unknown jurisdiction into permission by selecting
a convenient policy. Require all applicable scopes. Keep binding duties,
prohibitions and independently adopted ethical limits separate. A benefit score
cannot offset a prohibition. A conflict between duties, or between a duty and an
ethical limit, needs an authorized decision maker and a deadline. A reviewer
cannot waive a binding prohibition. A recognized exception must have its own
approved scope, evidence and expiry.

## Evaluation and delivery

1. **Admit the request.** Before collecting additional data, verify authority
   to process the minimum necessary inputs. Bind a stable request ID to the
   actor, purpose, subject or resource, exact payload, destination, jurisdiction
   set and evaluation time. The host derives these values from trusted sources.
   Reject conflicting reuse of the ID. Keep missing values distinct from false
   and zero. Untrusted clients cannot submit grants, decisions or stop orders.
2. **Pin the policy.** Resolve one approved, unexpired release covering all
   required scopes. The release lists mandatory controls, accepted evidence
   sources and obligations. A missing release, unsupported action, revoked
   approval or missing control prevents automatic delivery. Keep the approved
   revision and input snapshot together through evaluation.
3. **Evaluate without side effects.** Use a fresh stateful session and a finite
   budget. Restrict the policy pack to pure computation and generation of
   findings. Disallow external actions, unrestricted callbacks, early halt and
   hidden agenda groups in this profile. Never grant the evaluator delivery
   credentials. Validate the release before activation and isolate untrusted
   code outside the host. A rule transaction cannot undo an external effect.
4. **Collect all findings.** Treat any engine or query failure as a failed
   evaluation. Preserve the original error and discard partial results. For the
   restricted single-group example, reaching the budget is inconclusive even
   when the last firing might have finished the work. For continuous processing,
   do not publish a decision while a drain is required. Copy borrowed data
   before releasing its owner. Validate the expected control IDs, scope and
   cardinality before combining findings.
5. **Authorize at delivery.** Only the host may advance an eligible proposal.
   Independently verify permissions, approval separation, destination, content,
   obligations and revocation status again at the point of use. Bind the
   authorization to one action and expiry. Changed evidence or policy requires
   fresh evaluation. Record the decision and pending delivery atomically.
   Enforce recipient idempotency and reconcile uncertain delivery before any
   further attempt. Follow the [host transaction boundaries](../SCENARIOS.md#failure-and-production-adapters).

### Combining findings

Use the first applicable row for the action under consideration. Preserve all
reasons and track mandatory duties independently, even on a blocked action.

| Condition | Result | What the host does |
|---|---|---|
| Error, incomplete execution or malformed findings | HOLD | Preserve the failure, withhold delivery and alert the owner |
| A verified prohibition or stop order applies | BLOCK | Suppress that action and explain the applicable restriction |
| Material harm, ethical dispute, conflicting obligations or consequential judgment | REVIEW | Route to a qualified person with authority to change the outcome |
| Missing, stale, ambiguous or duplicate authorization, or unmet prerequisite | HOLD | Request correction and set a deadline |
| All required controls pass, one valid authorization covers the exact action and each prerequisite is met | ELIGIBLE | Perform the independent delivery check |

HOLD and REVIEW must not silently become a denial of service. If delay could
harm someone or miss a mandatory deadline, notify the responsible person
immediately and invoke the approved human process for that duty. For example,
blocking a public report does not cancel a separate obligation to notify a
regulator. Give the notification its own destination, authority and deadline.
Without a timely human path, keep the use case out of automated operation.

## Example — an aggregate report export

Run the example with `slate test --preset tests --filter engine_session_test`.
The case named **holds an aggregate export unless the completed policy run has
one scoped permit** uses real RFL rules and a test-only host decision function.
It sends no data. The synthetic scope key stands for the exact report, purpose
and recipient checked by the host. The example assumes those checks have
already run. A report free of direct identifiers can still identify someone
through a small group or linkage with another report. Route that risk to review.

| Evidence in the test | Expected result |
|---|---|
| A single matching grant active at time 10, identifiers and review both explicitly false | ELIGIBLE |
| Missing or duplicate grant, different scope, expiry at 10 or absent review field | HOLD |
| Review requested | REVIEW |
| Direct identifiers plus a review request | BLOCK |
| Valid grant plus a stop order | BLOCK |
| Only the higher-priority grant rule has fired when the budget ends | HOLD |

The grant deliberately fires before the stop order. An immediate send from
that rule would publish a blocked report. Waiting for completion and checking
all findings makes the stop order effective regardless of firing order.
The example covers one policy slice. It does not infer that an export is
lawful or anonymous.

## Release, monitoring and correction

- **Before rollout**, require traceability from each control to its source and
  boundary tests. Test changed recipients, expired exceptions, missing fields,
  conflicting scopes, reordered facts, budget exhaustion, revocation between
  evaluation and delivery, unavailable audit storage and duplicate delivery.
  Compare equivalent cases with irrelevant attributes varied. Where permitted,
  assess unequal impacts, error rates, delays and overturned decisions across
  affected groups. Review unexplained differences before release.
- **Start in shadow mode** with minimized, authorized data and no effects.
  Compare findings with independently adjudicated cases. Restrict initial
  rollout to the approved action and scope. Retain the previous policy revision
  for diagnosis. Roll back only to a still-approved, applicable revision.
  Otherwise suspend automation and preserve the human process.
- **Keep decisions contestable.** Provide an accessible explanation, a way to
  correct facts, a human contact and an appeal deadline. Record the policy
  revision, relevant evidence references, reason codes, approvals, expiry and
  delivery receipt. Restrict access and set retention limits. Avoid copying
  sensitive payloads into logs. Investigate complaints and near misses,
  suspend affected actions, identify affected cases and record remediation.
  Replaying a decision for investigation never authorizes delivery.

## Reference points

The [OECD AI Principles](https://www.oecd.org/en/topics/sub-issues/ai-principles.html)
inform the emphasis on human rights, transparency and challenge. The
[NIST AI Risk Management Framework](https://www.nist.gov/itl/ai-risk-management-framework)
offers voluntary risk-management guidance. These references do not establish
that a particular rule engine is legally classified as AI. Where the
[EU GDPR](https://eur-lex.europa.eu/eli/reg/2016/679/oj/eng) applies, review
Article 5 on data processing principles and Article 22 on certain solely
automated decisions, including the scope, exceptions and safeguards relevant
to the deployment. Confirm local and sector-specific requirements separately.
