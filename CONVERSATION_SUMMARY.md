# pi-routewise: what we discussed and built (Dec 25–26, 2026)

## The goal

You want a cheap and capable coding-agent setup:
- **Pi**, the open-source coding agent, with your **Vercel AI Gateway** for cloud models.
- Your **Intel Mac** (128 GB RAM, no GPU) running local models through **Ollama**. That includes **Qwen3-Coder-Next**, which uses about 80 GB of RAM and is slow on CPU.

The question was how to send each prompt to the right model automatically, without paying for an extra AI call just to decide.

## How the thinking went

1. **Routing by keywords or prompt length doesn't work.** A big project makes everything look hard, so "what time is it?" would go to the priciest model. You also can't write rules for every phrasing or typo.
2. **Comparing meanings works.** A small local *embedding* model turns a prompt into numbers that capture its meaning. "Shoot the shit" and "chew the fat" land close together, and so do "what time is it" and "wut tiem iz it". Each new prompt is compared with past prompts whose results we already know.
3. **Your insight: a model's thinking time is a bad measure of difficulty.** You watched a reasoning model write a perfect SSH explanation, then spend 30 minutes counting words one by one and rewriting it. How long a model thinks shows its habits, not how hard the task is.
4. **So the backup "meter" never thinks.** A small model (`qwen3:4b`, thinking turned off) answers with ONE digit, 1–5. We read its confidence in each digit (log probabilities), so it can't overthink. Qwen3-Coder-Next is the wrong meter: too big, too slow, and busy with real work.
5. **You asked whether this already existed.** I checked first. Routers exist (best known: yeliu84/pi-model-router), but **none learn from what actually happened**. That part, your idea, is new.
6. **Credit assignment.** Don't score yes/no. Combine several signals into a score with a confidence, so one coincidence isn't treated as the cause. Watch for false positives and false negatives, such as:
   - asking for "the same thing for the next file" isn't a failure;
   - an outage isn't the model's fault;
   - a quick stop means you changed your mind.
7. **A control group.** You don't switch models enough by hand to learn what cheaper models can do. So it sometimes tries **one tier cheaper** on purpose, logs the odds, and does this only when it's likely to work and won't waste the prompt cache.
8. **Community data.** Anonymous, opt-in pooling of outcomes, so everyone learns faster. It contains no prompt text, and you can delete what you've shared.

## What pi-routewise does now (v0.3)

**Routing:**
- Your prompt is embedded locally.
- If the closest past prompts agree on a tier (cheap / standard / frontier), that tier is used.
- If they don't, the optional one-digit meter decides.
- Otherwise it uses your default tier. It never picks the most expensive one automatically.

**Cost guards:**
- Short follow-ups like "yes do it" stay on the current model.
- It never drops to a cheaper model mid-conversation, because that throws away the provider's prompt cache. That only happens at session start or after 5 idle minutes.

**Learning:**
- Each request gets a verdict from −1 to +1 with a confidence, decided when you send your next prompt.
- The signals are:
  - finished cleanly, or errored
  - tests passed or failed
  - you kept its edits or reverted them
  - your next message sounds like thanks or a correction
  - you re-asked the same thing
  - you asked the same thing for the next file
  - you moved on to something else
  - you switched models
  - it got stuck in a loop
- Outages, quick stops and clarifying questions count as neutral: nothing is learned from them.
- A miss followed by a success one tier up is the strongest evidence.
- If the retry fails too, the cheaper tier isn't blamed.

**Experiments (opt-in):** `/routewise experiments on 60%`. It sometimes tries one tier cheaper, but only when at least one similar past prompt worked on that tier and the evidence gives it at least a 60% chance of working. The more the evidence supports the cheaper tier, the more often it tries, capped at 20% of eligible prompts.

**Community (opt-in):**
- Anonymous records go to a local outbox. Nothing is sent until you preview it with `/routewise share`.
- Records hold no prompt text, file names or code.
- Optional "fingerprints" (shortened embeddings) make the shared data useful for routing, at a small privacy cost that the README explains.
- `/routewise community forget` deletes what you've shared.
- The server is one small file (`server/server.ts`) that anyone can run. It doesn't store IP addresses and publishes everything it holds.

**Monthly audit:**
- `/routewise audit` sends one compact digest to a strong model, which proposes changes as JSON.
- `/routewise apply` applies them only within safe limits and only after you confirm.

**Privacy:**
- Routing runs entirely on your machine.
- Secrets, passwords, keys, emails, your home folder and your username are stripped before anything is stored.
- `/routewise privacy` and `PRIVACY.md` list everything kept and everything that can leave.

**Added in v0.3 (the shadow-week pieces):**
- `/routewise note <text>`: filed with the session and request, read by the audit, never shared. The reply is honest about our blind spot for that request (from its signals), and adds a line when the local embedding model recognises the kind of problem (refused, unclear task, broken setup, too weak, overkill). It never mentions the person, their history or note counts. After a clear miss, a one-line hint about notes appears once per session.
- **Sharing is all in.** `community on` shares every request, good or bad, with fingerprints. The only separate choice is `vectors off`, which drops a field from all records rather than choosing records.
- **Switch direction.** Switching to a pricier model counts as a miss. Switching to a cheaper one means the route overpaid, not that the answer failed. A switch right after an answer, before your next prompt, counts as a verdict on that answer.
- **Context windows are rules.** A tier whose model can't hold the conversation is skipped up front and not blamed. A provider's "too long" error is logged as our bug, never the model's, and you're told at once.
- **Examples remember their model.** Change a tier's model and the old examples count for 0.3 until the new one builds its own record.
- **Alarms** for our own wiring (overflow, failed switch, embeddings down, library save failed), a **circuit breaker** (3 clear misses in a row pauses a tier for the session), and a **cost-spike** alarm (more than 5× a tier's usual).
- **Server publishes only crowds:** individual anonymous records, never about fewer than 25 different people. Rare models and embedding models become "other" (without prices or fingerprints), quiet weeks become their month, the rest is left out, and published records carry no contributor id. Records are released in batches of 25+ people a week after the week they arrived, and the published set is rebuilt once a day, so comparing downloads before and after someone's upload shows nothing.
- **A third review found 13 more problems; all fixed.** Among them: a lone person could slip through under a month label; one person's records could be spotted by diffing downloads; a private embedding model name leaked; a switch right after an outage was blamed on the model; cycling through models with Ctrl+P read as the wrong direction; the circuit breaker blamed the tier you switched to; "/routewise wrong <cheaper>" counted as a failure; one overflow could lock a tier out all session.
- **Known limit, written down in PRIVACY.md:** contributor ids aren't verified, so someone faking many ids could make a crowd look bigger. Small groups should use an upload key.

## What's proven and what isn't

**Proven, on a Windows PC with Node 26 and real Pi 1.12:**
- 32 unit tests pass.
- The strict type check against Pi's real types is clean.
- 12 end-to-end checks pass, driving real Pi against fake Ollama, fake model and community servers. They cover:
  - routing, the meter and shadow mode;
  - secrets never reaching disk;
  - the cache hold and follow-ups;
  - re-ask escalation, and "next file" not counting as a miss;
  - kept edits + passing tests + thanks adding up to a confident success;
  - experiments;
  - an anonymous community upload, with nothing published for a group of one;
  - a too-small model skipped up front, and a provider overflow logged as our bug with an alarm.

**Not proven yet:**
- Real embeddings and real models (the tests use fake ones).
- Speed on your Intel Mac.
- The audit round trip through a real frontier model.
- Whether the signal weights are right. They're sensible starting guesses, and the digest shows how each one lines up with outcomes so they can be tuned.
- No community server is hosted anywhere yet. Hosting one is a decision for you.

## A second review found real bugs, all now fixed

An independent review of the new code found:
- **The re-ask timer started at the wrong moment.** It counted from when you typed, not from when the answer arrived, so on any run longer than 2 minutes a re-ask was never noticed. The fake test model answers instantly, which hid this.
- **Experiments could start with no evidence at all.** They now need at least one similar past prompt that worked on the cheaper tier.
- **The cheaper tier could be blamed for runs it never did** (when the switch to it failed).
- **Every nearby example shared credit, even ones that voted the other way.** Now only the examples that voted for the tier that ran get credit or blame.
- **Model names could leak.** A deployment name like `acme-prod-gpt4o` would have been shared. Unknown names are now sent as `custom`.
- **Smaller issues:** a timing race, records lost or duplicated in uploads, scoring confidence when signals disagree, a test command hidden in a comment counting as a real test, and server limits.

All of these are fixed, and the tests were tightened so they can't pass for the wrong reason.

## Testing it on your Mac

1. Install Node 22.6 or newer (`brew install node`), Pi (`npm install -g @earendil-works/pi-coding-agent`) and Ollama.
2. `ollama pull embeddinggemma` (and optionally `ollama pull qwen3:4b` for the meter).
3. Unzip `pi-routewise.zip`, then in that folder:
   - `npm install`
   - `npm test`
   - `npm run test:e2e`
   
   This confirms everything works on the Mac before you touch real models.
4. `pi install ./pi-routewise`. Then in Pi, run `/routewise setup` and pick your cheap / standard / frontier models.
5. Use Pi normally for about a week in **shadow mode** (the default). It only watches and learns.
6. Run `/routewise digest` and read the file it writes. Does what it *would* have done look sensible?
7. If yes: `/routewise mode route`, and optionally `/routewise experiments on 60%`.
8. After a few weeks: `/routewise audit`.

Things to note while testing (they make the write-up):
- How long embedding takes per prompt on the Intel CPU (it's in the digest as embed time).
- How often the library decides versus the meter versus the default.
- Cost per tier before and after switching to route mode.

## Publishing and jobs

- Nothing has been published. Publishing to npm or GitHub would make it public under your name, and that's your call.
- My suggestion, in order:
  1. Put it on GitHub as your own project.
  2. After a couple of weeks of real use, write a short post with real numbers ("cut my model costs by X% while keeping Y% success").
  3. Then open a friendly issue on yeliu84/pi-model-router offering outcome learning as something their router could use.
- The first two show you can build and measure. The third shows you can work with others.
- The name "pindsight" is a fun pun. Check that it's free on npm if you prefer it. "pi-hindsight" was already taken.

## Design decisions after v0.2 (the shadow-week pieces are built in v0.3; the rest waits for real data)

These came up after the build. They're agreed directions, not code yet.

**Linking evidence across turns**
- **Before and after do different jobs.** The prompt after a request is evidence about it: thanks, a correction, a re-ask. The prompts before it are context: what task it belongs to.
- **Don't decay credit by turn distance.** A fixed fade over, say, 5 turns blames requests for what the turns in between did, and counts one signal several times. Instead, link a late signal to the request that shares something with it:
  - the same file (file hashes already show which request's edit you undid, however long ago);
  - the same tests;
  - the same topic (similar meaning).
- **Task boundaries:** a long pause **plus** a change of topic ends a task. A pause alone could be lunch. Evidence never crosses a task boundary.
- **Judge whole tasks as separate records:** turns, total cost, tiers used, and how it ended. That gives **cost per completed task**, the measure that matters most. Don't spread a task's outcome across its turns.

**Similar requests**
- **Within one task**, near-identical requests are one attempt, not several. Each extra one counts only for what's new in it: `weight = 1 − similarity to the closest earlier request in the task`. Identical ones count as about 1, unrelated ones as 2. Nothing cancels out and nothing is counted twice.
- **Across different tasks**, similar requests are separate trials, so each counts fully. Agreement makes routing more confident.
- **Near-identical requests with opposite outcomes** mean something the embedding can't see decides the result (file size, codebase state, how much context was loaded). Flag these for the audit. Don't average them away.

**Fresh starts ("fumigation")**
- Track them as a task outcome: files back to how they were, `git reset`/`checkout`/`stash`, deleting what the agent made, "start over" prompts, or leaving the task.
- What comes next decides who's at fault:
  - the same tier succeeds after you reword → the question was wrong, so the tier isn't blamed;
  - it only succeeds one tier up → blame the tier;
  - nothing succeeds → the task is unresolved, and no route is blamed.

**People are noisy. Don't diagnose them.**
- **Never infer mood, health or mental state.** It would be profiling, it's unreliable, and it isn't needed. The line: measure outcomes of work, never traits or states of the person.
- **Handle a bad day statistically:**
  - count a session whose failure rate is far above your usual rate for less, as a whole;
  - rely on volume;
  - an angry correction counts like any other correction, no more.
- ~~**The user can tell it.** `/routewise ignore today`, or a "count this session?" question.~~ **Cut (Dec 26):** both would be used on bad days and skew the data. Notes replace them.
- A session full of impossible requests, switching models each time, is **one unresolved task** ("variance"), not a failure on every turn.

**Notes and asking**
- `/routewise note <text>` files a note with the session and request. It's redacted, kept local, shown in the digest, and never shared.
- Most people will never write one (0.05% is realistic), so notes are a check on the inferences, not the main data source.
- A **one-key "Was that OK? y/n"** gets more answers. Ask at most once a day, and only when the verdict is uncertain and the answer would teach something.
- Over time, the audit groups notes and answers into kinds and uses them to tune the signal weights. That means moving the weights into the config, with safe limits.

**Switching models by hand**
- It's one of the heaviest signals, and **direction matters**:
  - switching **up** means the model was too weak (a miss);
  - switching **down** means the model was overkill (the route overpaid, but it didn't fail).
- A switch right after an answer, before the next prompt, is a verdict on that answer.
- **Across sessions:** ending a session (`/new` or a fork), starting the next one soon on the **same** topic, and switching models is a very strong sign the old tier failed. It's added later as a correction to the earlier request. Both conditions are required: soon, and the same topic.

**Models aren't a ladder**
- They differ in what they'll do (content policy), how well they reason, and how much they can hold (context window).
- **Context window:** check it before routing. Pi knows every model's `contextWindow`. Rule out tiers that can't fit the request. An overflow is **our bug**, not a weakness of the model. Raise an alarm, and never count it against the model.
- **Store each example with the model that produced it.** If you change which model fills a tier, the old examples count for less.
- **Refusals belong to the model, not the task.**
  - Before sending a prompt close to ones this model refused, ask: **"Rephrase?"** if it was a wording problem (it did similar prompts worded differently), or **"Switch model?"** if it won't touch the topic.
  - Grade the warning itself, so false alarms make it stricter.
  - Flag refusals to the user. Never silently shop for a model that will do anything.
- **"Impossible"** means no tier *you have* succeeds, recorded per model. For those, the cheapest model is the right route.
- **Track how each model takes correction.** If a model often doubles down instead of changing course, switch after the first correction instead of letting it argue at your expense.

**Alarms**

| Kind | Examples | When |
|---|---|---|
| Our wiring | Context-window miscount, embeddings down, failed switches | Immediately: tell the user, fall back, log as our bug |
| Money burning | Costs suddenly far above usual, repeated expensive failures | Immediately: pause that route for the session |
| Model drift | Success falling, refusals rising | Weekly |
| Tuning | Thresholds and weights | Monthly audit |

Instant **protective** actions (circuit breakers that reset next session) are fine. Instant **learning** isn't, because single signals are noisy.

**Privacy of individual cases**
- Alarms and "Was that OK?" questions go only to the user, on their own machine.
- **Shared results are published only as counts across many people** (at least a few dozen per group), never as single cases. Even anonymous records can identify someone when the combination is rare.
- **Built in v0.3:** the server publishes nothing about fewer than 25 people (see above).

**Transparency without nagging** (your call, Dec 26)
- **Private by default, transparent on request.** Sharing is off until someone turns it on. There's one clear consent step, and no reminders to opt in or out.
- **No warning when a group nears the threshold.** Nothing below it is ever published, so there's nothing to warn about, and the warning itself would hint "your group is small".
- Everything is checkable for whoever cares: `/routewise privacy` and `PRIVACY.md`.
- **Speak up only when it's owed:** ask again before collecting anything new, and say so if something goes wrong on a server.

**Keep it simple where you can**
- Known facts (context windows, prices, our bugs) become fixed rules.
- Big, frequent effects become learned weights.
- Interactions between factors are found by the audit and added only once the data shows them more than once. Otherwise there are too many combinations to learn from one person's data.

### Build order

**Before or during the shadow week:** all built in v0.3 (note, switch direction, context windows, model per example, alarms and circuit breaker, crowds-only server).

**After the shadow week, guided by real data:**
- per-model refusals and the check before sending
- tasks, fresh starts and session weighting
- linking a retry in a new session to the session before it
- discounting near-duplicates within a task
- "no tier succeeds" groups
- how each model takes correction
- the one-key "Was that OK?"
- tuning the weights from notes

## Money: donations only, for now (Dec 26)

To encourage interest and use, no paid tier for now. Just an unobtrusive **Buy Me a Coffee** link: one line in the README and the `funding` field in package.json (so it shows in `npm fund`). Nothing inside the tool asks for money. **Replace `YOUR_USERNAME`** in README.md and package.json with your real username before publishing.

The business model below is **parked**: kept for later, not for now.

## Business model (parked)

**Pay with money OR share your data anonymously**, for the features that are made of pooled data. Everything local stays free.

| Who | Gets |
|---|---|
| Everyone, free forever | All local routing, learning, audits, notes |
| Contributors (sharing on) | Pooled data: community pull and community-informed routing |
| People who can't share (sensitive work) | The same pooled access for a modest price tied to real server costs |
| Teams and companies | A private pooled server for their developers; data stays inside their org. Probably where the real money is |

What keeps it fair:
- Only gate features built from pooled data. Never hold local features hostage.
- One clear sentence explaining the trade. No guilt, no nagging. A one-time, factual note when community data would have helped is fine.
- Keep the price modest and tied to cost. In the EU, "pay or consent" is legally contested, and a low, honest price is what keeps it defensible.
- Never sell the data. Publish aggregate findings for free as marketing.

Timing:
- Don't gate pulling until the pool is worth something.
- Early contributors get free access for life. That's the incentive to opt in early, when it matters most.

Enforcement: the server issues a monthly access key on upload and stores only its hash and the month. It learns "some contributor pulled", a small cost that's written down. Anonymous tokens (Privacy Pass) could remove it later.

Licensing options:
- **Client:** keep it MIT so anyone can use it locally. That's what gets installs and trust.
- **Server:** a source-available license like FSL or BSL stops someone from hosting your server as a competing service, while still letting people read and self-host it.

Realistic order: the write-up with real numbers and the public repo help a job search within weeks. Paid tiers need users first, so expect months.

## Data-quality rules decided Dec 26

- **No cherry-picking.** Never offer a way to pick which requests, sessions, days or signals get shared. People would use it on bad days, which inflates every success rate. "Ignore today" and the "this session looks unusual, count it?" question are **cut** for this reason. Notes add context without erasing anything.
- **Dropping a whole field is OK** (fingerprints off), because every record is still complete for what it's used for. Expect the fingerprinted pool to lean toward less sensitive work; note it in any write-up.
- **Deleting everything stays.** `community forget` removes a whole person, not their bad days, so it barely skews anything, and it's a legal right in the EU.
- **Note replies talk about the note, never the person.** No counts, no dates, no "you've been...". Admitting our blind spots is the encouragement.

## Breaking downward spirals (built Dec 26)

Your observation: lines like "you're trying to sabotage this" read to a model like a role description ("you are a professional python developer...") and can start a downward spiral.
- **Frustration counts as a correction** ("you've got to be kidding me", "are you stupid?"), and the next prompt goes up a tier, ignoring the cache. Same weight as a calm correction, never more. After passing tests it may be delight, so no escalation then.
- **A pause before accusations,** only after a bad answer, at most once a session: a short explanation of how the model reads it, then: send as is / reword / start fresh / send and don't ask again. It never blocks or rewrites the message. If it misfires in real use, cut the pause and keep the fresh start.
- **`/routewise fresh`** is the most valuable piece. Switching models alone carries the spiral over, because the new model reads the same conversation. Fresh opens a new session with a handoff in the editor: goal, latest requests (accusations and angry corrections left out, using local embeddings), files changed, last failure.
- **At the top tier,** a miss suggests a different model family or a fresh start. Picking a different family automatically comes with the within-tier feature below.
- **Tests:** 32 unit tests and 12 end-to-end checks pass. The pause itself only shows in interactive Pi, so it's untested until your Mac.

## Next big feature: picking the best model within a tier (Dec 26)

The tier ladder decides **how much to pay**. This decides **who's best at this kind of work, for the same money.** It's the better direction than chasing revenue.

- **Tiers become groups:** `standard: [sonnet, gpt-x, gemini]`. Pick the tier first, then the model within it.
- **The library already records the model on each example**, so within a tier the nearest past prompts vote by model: which one has succeeded on prompts like this.
- **Choose with Thompson sampling** (a slot machine with memory). Each model has a success estimate for prompts like this; it usually picks the best and sometimes tries another. No hand-written "model X is bad at Y" rules: the evidence learns it, and keeps up as models change.
- **Same price means experiments are nearly free**, so it can explore much more than the downward experiments do.
- **Known strengths only as a weak starting guess** (community stats, public benchmarks). Your results override them quickly.
- **Prompt-cache rule still applies:** only switch models at a session start or after a pause.
- **Community data matters most here:** records already use public model ids, so everyone's results teach "who's good at what".
- **Catch:** each extra model splits the evidence. Start with two models in one tier, after the shadow week shows how much data you generate.

## Ideas for later

- **Overnight replay:** run the day's read-only prompts (explain, review) through your local Qwen3-Coder-Next while you sleep. It costs nothing and gives more comparison data. Grading those answers can be batched into the monthly audit.
- **Fit the signal weights to real data** instead of using guesses, once there are a few hundred verdicts.
- **Host a community server**, for example on your Vercel or any small server. Public hosting needs your decision about privacy, moderation and cost.

## Files in the export

- `CONVERSATION_SUMMARY.md`: this file.
- `pi-routewise.zip`: the whole project without `node_modules` (run `npm install` after unzipping).
  - `README.md` explains everything in detail.
  - `src/` holds the extension.
  - `server/` holds the community server.
  - `test/` holds the tests.
