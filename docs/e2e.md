# End-to-end calls

Calls between two phones that no server in the middle can listen to, with keys a future quantum computer cannot recover, and a short code the two people read out to prove nobody is in the middle. Quantum-safe to the server ([sip.md](sip.md#quantum-safe), step 1) covers the phone's leg to its server; this covers the whole call. Files: [`sip/modules/t48e2e`](../sip/modules/t48e2e). Status: working between two baresips off the phone, and on the screens of both models (below).

## Summary

- An account with SRTP set to DTLS-SRTP now does **DTLS 1.3 with the post-quantum hybrid X25519MLKEM768** when the far end can (OpenSSL 4.1), and DTLS 1.2 as before when it cannot.
- Each phone has an **identity key**, ML-DSA-65, made once and kept. Its certificate is the one it shows another phone like itself in DTLS 1.3, so their authentication is post-quantum too.
- Both phones show a **four-character code**, such as `on6x`. If the two people read out the same code, nobody is in the middle. A **commitment** step stops a man in the middle from choosing his keys until the codes match: his chance is one in a million per call.
- **Remembered keys:** once a code is confirmed, the phone remembers the far end's key for that SIP address. Later calls are verified by it alone; a different key is a warning.
- **Levels:** end to end (DTLS 1.3, post-quantum, not verified) and end to end, verified (code confirmed, or key remembered). **Quantum-safe only** can require either.
- **Against an attacker today**, not only a future quantum computer: on one reading of the NSA's advisory Immediate Actions to Push Toward Post-Quantum (December 2026, [sip.md](sip.md#quantum-safe)), 256-bit elliptic curves (P-256, X25519, Ed25519) may be weak now, and P-384 is a stopgap. The code and remembered keys rest on ML-DSA and SHA-256, not on any curve, so they still stop a man in the middle. What still rests on classical curves: the X25519 half of the hybrid (harmless while ML-KEM holds), and a far end that is not a phone like this one, which sees a P-384 certificate and is only as well authenticated as that ([Threat model](#threat-model)).

## The call

An account with `srtp=dtls` uses the `t48e2e` module for its media, in place of baresip's `dtls_srtp`, which it is modelled on.

- **DTLS 1.3 with an ML-KEM hybrid.** X25519MLKEM768 first, then SecP384r1MLKEM1024 and SecP256r1MLKEM768, then for a far end with no hybrid secp384r1 ahead of x25519 and P-256 (the order libre is patched to offer, [sip.md](sip.md#quantum-safe)). TLS 1.3's key schedule makes the SRTP keys from both X25519 and ML-KEM-768, so they stay secret while either holds. `use_srtp` and the exporter work in DTLS 1.3 as in 1.2 (RFC 9147).
- **Two certificates.** The phone's ML-DSA-65 identity certificate, kept in `/data/config/e2e/identity.pem`, and a P-384 one made at each start (P-256 until 2026-12-06). Both are self-signed with no expiry; nothing checks their dates.
- **Who sees which.** The SDP's standard `a=fingerprint` names only the P-384 certificate, and a second attribute, `a=t48e2e-fingerprint`, names the identity. A far end whose SDP has `a=t48e2e-fingerprint` too is a phone like this one: it is shown the ML-DSA certificate in DTLS 1.3. Anyone else is shown the P-384 one, whatever it can do: other DTLS-SRTP stacks read one fingerprint, and one on OpenSSL 4.1 would otherwise be offered an ML-DSA certificate its `a=fingerprint` does not name (baresip's own `dtls_srtp` on OpenSSL 4.1 is tested below). A far end that named an identity must show it: a P-384 certificate from it ends the call (`refused,not its identity`), and if it sends no codes it counts as withholding them. A server that strips the attribute from both sides gets the P-384 certificates shown. On a first call that cannot be told from a far end that has no identity, which is why the levels below never say more than the code proves; once the identity is remembered, it is a changed key.
- **Checking the far end.** An ML-DSA certificate must match an `a=t48e2e-fingerprint`, anything else an `a=fingerprint`, by SHA-256, SHA-384 or SHA-512, at session or media level.
- **One certificate per call.** Every DTLS connection of the call's audio (RTP, RTCP) must show the same certificate as the first; otherwise the call is ended. An SDP may list several fingerprints, and the code covers one connection. A second DTLS connection on a component that is already keyed is not taken.
- **rtcp-mux** is offered on DTLS-SRTP accounts (`t48-sip` adds `rtcp_mux=yes`): RTP and RTCP on one port, so one handshake rather than two. Without it, each component has its own DTLS connection, and each is checked.
- **No renegotiation** (`SSL_OP_NO_RENEGOTIATION`), and a connection that is not post-quantum under a post-quantum RTP connection (RTCP without rtcp-mux) makes the whole call classic, not end to end.
- **Modules.** `t48-sip` puts into baresip's config each module an account needs (`srtp.so`, `t48e2e.so`, `t48pq.so`), and turns an older config's `dtls_srtp.so` into `t48e2e.so`, so an owner's config kept from before (`/data/local/sip/config`) cannot leave an end-to-end account on plain RTP. t48pq also counts an account as end to end only while `t48e2e` is loaded, and checks that its audio is secure 15 s after the answer.
- **Fail closed.** From the moment the media exists, nothing that looks like RTP or RTCP leaves or is played on its sockets until that socket's keys are in. The audio counts as secure only once its RTP connection, and RTCP's when it has its own, has passed every check; RTCP finishing first changes nothing. In an `e2e` account every connection, RTCP's too, must be post-quantum.
- **DTLS before the answer.** The calling phone learns its DTLS role only from the answer, and the answering phone, the DTLS client, sends its ClientHello as it answers, over the media path, which usually beats the answer through the server. That DTLS is held (8 datagrams, 16 KB at most) and, once the answer is in, handed to the DTLS server if it came from the address the answer's SDP names (RTP's, or RTCP's without rtcp-mux); the rest is dropped, and a DTLS client drops it all. Until a component is keyed, DTLS from any other address is dropped too, so a stranger spraying ClientHellos at the port range cannot take its one DTLS connection or make the phone send its server flight. Before the answer only the first byte is looked at; after it, only the record header, for the count of ClientHellos sent again in the log. The certificate shown and every check are as for any other connection. A far end that sends its media from an address other than the one in its SDP (behind NAT, without a relay) gets no DTLS at all; its audio could not reach it either. Before this, the first ClientHello was dropped and the audio started a second late, while OpenSSL waited to send it again.
- **DTLS 1.2 far ends** get a plain DTLS-SRTP call, as before, unless the account is Quantum-safe only (below).
- **No identity key, no call.** If `identity.pem` is there but cannot be read, every call on a DTLS-SRTP account is refused, never made in plain RTP: the log says `identity key /data/config/e2e/identity.pem unusable; move it away to make a new one`.
- **Randomness.** The identity key is made the first time a DTLS-SRTP account starts or calls with the random number generator seeded, and each code's nonce needs the same. Linux 3.17 and later say when it is (getrandom). Linux 3.6, the fallback kernel, cannot, and its pool gathers little at boot. So the `seed` service saves a seed with `seedrng` once the phone has been up 15 minutes, and every six hours, leaves `/data/seed/aged` and writes `/run/t48-seeded`, which is what counts as seeded there; at the next boot `rcS` feeds the seed in and, only if `seedrng` succeeded and such a seed exists, writes `/run/t48-seeded` at once. The phone is switched off by pulling the power, so there is no seed saved at shutdown. Until it is seeded, an account held to end to end takes no call, in or out (the log: `call refused: random seed not saved yet`; the screen: **Not ready: random seed not saved yet**), and other DTLS-SRTP accounts make no identity, show the P-384 certificate only, show no code, and count as classic, not end to end.

## The code

After the DTLS handshake, the two phones run a short exchange inside the DTLS connection, then each shows the same four characters if, and only if, they share one connection with nobody in the middle.

**Inputs**, the same on both sides when nobody is in the middle:

- `E`: 32 bytes from the DTLS exporter, label `EXPERIMENTAL t48 e2e sas` (RFC 5705), no context. It depends on the whole handshake: both key shares, so the ML-KEM secret, and the server's certificate.
- `fpC`, `fpS`: SHA-256 of the DTLS client's and server's certificates, as each side saw them. TLS 1.3 derives the exporter before the client's certificate is sent, so the client's is added here.

**Steps:**

1. Each side picks a random 32-byte nonce `N` and sends its **commitment** `C = SHA-256("t48e2e commit\0" | role | E | fpC | fpS | N)`, where role is `C` for the DTLS client and `S` for the server.
2. A side sends its `N` only once it holds the other's `C`.
3. On the other's `N`, a side checks it opens the other's `C`; if not, or if the other's `C` ever changes, it shows no code and warns: someone may be in the middle.
4. The **code** is the first 20 bits of `SHA-256("t48e2e sas\0" | E | fpC | fpS | N_client | N_server)`, as four characters of z-base-32 (`ybndrfg8ejkmcpqxot1uwisza345h769`: no `0`, `l`, `v` or `2`), ZRTP's alphabet.

**On the wire:** DTLS application data on the audio's RTP connection. A message is `"T48E" | 1 | flags | C [| N]`, 38 or 70 bytes; flags say N follows, the sender holds the other's N, and the sender knows the other holds its own. Each side repeats its message every 500 ms (for 20 s) and answers each message that is not a last word, so a lost packet costs a round trip. The unit test finishes 1000 of 1000 exchanges with half of all messages lost.

**Why DTLS application data:** it travels the same 5-tuple as the DTLS handshake and the SRTP, demultiplexed by its first byte (RFC 7983), so any relay or B2BUA that lets DTLS-SRTP through passes it too. RTP header extensions are stripped or rewritten by some SBCs, and the SIP path belongs to the server, which is the party we do not trust. Nothing is added to the SDP: a far end without the exchange (a browser) ignores the data, and no code appears.

**Why 20 bits, four characters:** one in 1,048,576 per call for a man in the middle, as ZRTP's base-32 code. Four characters fit beside the call on both models and are quick to say; two PGP words would be friendlier aloud but give 16 bits in twice the space.

**Once per call.** A call shows the code of its first DTLS connection; a later connection with another certificate ends the call rather than giving a second draw.

**When it fails.** Each failure is an event (`sas_failed,<why>`):

| Why | Means | `e2e` and `verified` accounts | Other accounts |
|---|---|---|---|
| `mismatch` | a nonce that does not open its commitment, or a commitment that changed | the call is ended: `refused,code mismatch` | unverified, a warning: someone may be in the middle |
| `withheld` | the far end committed but never revealed | ended: `refused,code withheld` | the same warning |
| `unacknowledged` | we have the code, the far end never said it has ours | a warning; the call goes on, and a remembered key stays verified | a warning |
| `none` | the far end sent nothing: it has no codes (a browser, another phone stack). From a far end that named an identity this is `withheld` instead | no code to confirm | no code to confirm |
| `no random seed` | see Randomness above | no code | no code |

**Confirm** is taken only once both sides have the code and know the other has it, and never after a failure. A man in the middle can stop the exchange on one leg so that one phone shows a code and the other does not; so a missing code is not neutral. The rule for the screens: **if either phone has no code, do not confirm**, and the screen says so.

## On the screen

- **During a call**, beside Encrypted: **End to end, not verified** (amber) once the call's DTLS is post-quantum, and **End to end, verified** (green) once the code is confirmed or the far end's key is the one remembered. Neither says the server cannot listen: before the code is read, a server in the middle cannot be ruled out. They take the place of Quantum-safe to server, which says less.
- **The code** shows under the time once both phones have it (`Code on6x`), with a **Confirm** button beside it on the T48S and **Confirm** on the third soft key of the T46S, in place of Transfer. Confirm asks baresip (`e2e_confirm`), and the level turns to verified when it says so. There is no Confirm after a failure, or while one phone may not have the code.
- **Warnings**, in red over the code: `Key changed: compare the code` (on the T46S `Key changed: code k7qe`), and `Code check failed: possible eavesdropper`. A changed key is what a restore from backup, a factory reset or a new phone look like, as well as someone in the middle; only reading out the code tells them apart. A far end with no codes: `No code from the far end`, in grey; the rule for the people is then not to confirm on the other phone either.
- **Before a call**, an account held to a level says so after its name on the idle screen, `to server`, `end to end` or `verified`, and in its Settings Status, `Registered, To server`, `Registered, End to end`, `Registered, Verified`.
- **A call ended** by these rules says why: **Not end to end**, **Not verified**, **Code check failed** (also for a certificate the far end's SDP or identity did not match), or **Not ready: random seed not saved yet** for a call an account held to end to end cannot make or take until the phone's random numbers are seeded.
- **Early media** (a 183 with audio) is not played on a Verified account: it comes from whoever the server chooses and can never be verified. Its audio starts at the answer, and its 60 s run from there.
- A restarted shell picks the state back up from t48ctrl's catch-up.

![The code, with Confirm](img/phone-in-call-e2e-code.png) ![Verified](img/phone-in-call-e2e-verified.png)

![A changed key](img/phone-in-call-e2e-key-changed.png) ![The code failed](img/phone-in-call-e2e-code-failed.png)

![No code from the far end](img/phone-in-call-e2e-no-code.png) ![Ended, not verified in time](img/phone-call-not-verified.png)

![An account held to end to end](img/phone-idle-e2e.png) ![Not ready: random seed not saved yet](img/phone-call-not-ready.png)

![On the T46S: the code, Confirm on the third key](img/t46s-in-call-e2e-code.png) ![Verified](img/t46s-in-call-e2e-verified.png)

![A changed key](img/t46s-in-call-e2e-key-changed.png) ![The code failed](img/t46s-in-call-e2e-code-failed.png) ![Verified only](img/t46s-idle-e2e.png)

![Quantum-safe only's levels](img/settings-account-e2e.png)

## Remembered keys

- **Confirm** (`e2e_confirm` on the control socket; Confirm on the call screen) stores the far end's ML-DSA certificate fingerprint for its SIP address in `/data/config/e2e/peers`, one line each with the key type and when it was remembered in seconds since 1970: `sip:bob@example.com mldsa65 2cad2765... 1796504013`. A line from before dates were kept has no fourth field, and is read with no date. Only a confirmed key is remembered: an unconfirmed call teaches the phone nothing. Only ML-DSA identities are remembered, so `verified,remembered` always rests on ML-DSA. A code confirmed with a far end that showed a P-384 certificate verifies that call only.
- **The address** is the far end's SIP address without display name, port or parameters, the host in lower case (`"Bob" <sip:bob@Example.com:5061;transport=tls>` is `sip:bob@example.com`). A far end that is not a `sip:` or `sips:` address gets no remembered key.
- **A later call** whose certificate matches is **verified** at once. DTLS 1.3 has the far end sign the handshake with that key (ML-DSA-65), so only its holder can show it.
- **A different key** is a warning (`key_changed`) and the call is unverified, with a code to compare; confirming it replaces the old key. A new phone, a factory reset, a restore from backup (the identity is not in it), or someone in the middle all look like this, and only reading out the code tells them apart. A remembered phone that now shows a P-384 certificate counts as changed too.
- At most 1000 people; the oldest goes first. The folder is made root's alone (0700) even if it was there before, written as the settings are (beside the old file, synced, renamed over it), and not in the settings backup: the identity belongs to the phone, and a copy elsewhere could pose as it. `identity.pem` is made only when there is none, never over one that is there, damaged or unreadable.

## Remembered keys on the screen

Settings, Accounts, Advanced, Remembered keys, and the same under Accounts, Advanced on the web setup page. Phone-wide, under Advanced, because the keys are: an address may be called from any account, and Advanced is where the phone-wide security settings, Certificates and Block direct calls, already are.

- **This phone's key**: the phone shows its identity fingerprint as the first 16 hex digits of its SHA-256 in groups of 4 (`3f2a 9c01 77de 0b4e`). The web setup page shows the same short form and all 64 digits, in groups of 4, so two owners can compare out of band. `Not made yet` until the identity exists: when the random numbers are not seeded yet, or no DTLS-SRTP account has started or called since.
- **Remembered**: each person's address, the same short fingerprint, and the date it was remembered. Newest first, 100 on a page, with Show older and Show newer. A line from before dates has none.
- **Forget** asks first (`Forget the key for 1002@example.com?`); **Forget all** asks first too, and says the next call to each is a first call. On the web setup page each is a Confirm tick box and the button. Forgetting means the next call to that address is a first call again: no remembered key, and a code to compare.
- The list and the forgetting are t48e2e's, through `e2e_keys`, `e2e_identity` and `e2e_forget` on the control socket: the module stays the only writer of `peers`. With no phone service the page says `No service`.
- Forget is not on the call screen: the list is in Settings, not on a call.

![Remembered keys](img/phone-settings-e2e-keys.png) ![the question](img/phone-settings-e2e-forget.png)

![On the T46S](img/t46s-settings-e2e-keys.png) ![On the web setup page](img/web-e2e-keys.png)

## Quantum-safe only

Per account under Advanced, on the phone and the web setup page (`quantum_safe_only` in its settings file): **Off**, **To server** (`on`, [sip.md](sip.md#quantum-safe)), **End to end**, **Verified**. Each level holds the account to the ones before it as well: End to end and Verified need a quantum-safe TLS connection to the server (a post-quantum key exchange and an ML-DSA chain), as To server does (t48pq checks every request), and make the audio DTLS-SRTP rather than SDES.

| Value | Takes | Refuses |
|---|---|---|
| `e2e` | DTLS 1.3 with an ML-KEM group, over a quantum-safe connection to the server | DTLS 1.2 or a classic group, before any audio flows: `refused,DTLSv1.2`; and what To server refuses |
| `verified` | the same, verified by a remembered key, or confirmed within 60 s | as `e2e`; and a call not verified 60 s after it was answered is ended, whatever its DTLS has done: `refused,not verified` |

Either makes SRTP DTLS-SRTP, and ends a call whose code fails (above). The 60 s run from the answer; a Verified account plays no early media. A first call cannot be verified before it starts, so `verified` gives the two people a minute to read the code; a known contact is verified before the first word.

## Events and commands

`t48e2e` tells the shell what happens as MODULE events (`"param":"t48e2e,<what>,<detail>"`, with the call): `e2e,<group>`, `classic,<protocol>`, `key_changed`, `verified,remembered`, `sas,<code>` (once both phones have the code), `verified,confirmed`, `sas_failed,<why>`, `refused,<why>`. t48ctrl adds the state to every call event and its catch-up: `e2e`, `sas`, `sasfail`, `keychanged` ([sip.md](sip.md#control-interface)). Commands take the call id, which may be left out only while there is one call: `e2e_confirm`, and `e2e_status`, which prints `level=e2e proto=DTLSv1.3 group=X25519MLKEM768 key=new sas=on6x contact=sip:bob@example.com peer=<fingerprint>` (`key` is new, same, changed, or classic for a P-384 certificate).

For the screens, and the only way to read or change the store: `e2e_keys [offset [limit]]` prints `total=N;` and then one record per person, newest first, `contact shortfp when;` (`-` for a line from before dates), 100 at most in one answer: the phone asks for the page it shows, and the web setup page asks for them a page at a time. A whole list in one answer would be too big for t48ctrl's socket, which drops a client that cannot take it all at once. `e2e_identity` prints `made <64 hex>`, `none` or `broken`; `e2e_forget <aor>|all` forgets one person or everyone, and the next call to them is a first call.

## Threat model

**Who we defend against:**

- A **recorder** that keeps every packet today and has a large quantum computer later.
- An **attacker on today's elliptic curves.** The NSA's advisory Immediate Actions to Push Toward Post-Quantum (December 2026; [sip.md](sip.md#quantum-safe) links it) asks for an inventory of curves other than P-384 and P-521 and treats P-384 and RSA-3072 as a stopgap; some cryptographers read it as saying 256-bit curves (P-256, X25519, Ed25519) may be weak now, not only to a future quantum computer. We assume they may be. Such an attacker could forge a classical signature or certificate today, and so sit in the middle wherever authentication rests on one.
- **Anyone on the network path**, active or passive.
- **The SIP server or a B2BUA**, which sees and may rewrite the signalling: it can swap the fingerprints in the SDP, send the call somewhere else, and terminate DTLS on both legs to sit in the middle.
- A **media relay**, which can drop, delay, replay or alter packets.

**Out of scope:** a phone that is itself compromised; the person at the other end; who calls whom and when (step 1 covers the signalling only as far as the server); stopping a call (anyone in the path can drop packets); and two people who do not compare the code.

**Why it holds:**

1. **Confidentiality against the recorder.** The SRTP keys come from the DTLS 1.3 key schedule over the X25519MLKEM768 shared secret, which is secret as long as either X25519 or ML-KEM-768 is unbroken. A quantum computer, or a classical attack on 256-bit curves, breaks X25519, not ML-KEM, so the X25519 half does not matter while ML-KEM holds. Recording needs no authentication to be broken later, so the hybrid key exchange alone settles this.
2. **A man in the middle is seen.** Say mallory terminates both legs: alice's DTLS connection is with mallory (exporter `E1`) and so is bob's (`E2`). Alice's code is `H(E1, fps, N_A, N_M1)`. `E1` and both fingerprints are fixed when the handshake ends, before any commitment. Alice sends `N_A` only after she holds mallory's commitment `C_M1`, which fixes `N_M1` (finding another nonce that opens it needs a SHA-256 second preimage). And `C_A` hides `N_A`, 256 random bits, until then. So at the moment mallory has fixed everything that goes into alice's code, it is still a uniformly random 20-bit value to him, whatever he knows about bob's leg, even bob's whole code. Each leg is the same, so the codes match with probability 2^-20, however mallory orders the two legs.
3. **Grinding does not help.** In plain DTLS the server side picks its key share after seeing the client's, so a man in the middle could try key shares until an exporter-only code matched, in milliseconds. Here the exporter is fixed before the nonces, and alice's nonce, which mallory cannot see in time, decides the code. A new try needs a new DTLS connection, which inside a call ends the call, and a new call is a new code the people see.
4. **Relaying the messages fails.** The commitment includes `E` and the role, so alice's commitment does not open for bob's connection, and the reverse (`relayed:` in the unit test).
5. **No downgrade.** DTLS 1.3 signs the version and the key exchange into the handshake, and its ServerHello marks a downgrade to 1.2; a server that wants a classic key exchange must terminate DTLS itself, which is case 2, and Quantum-safe only refuses it. Stripping `a=t48e2e-fingerprint` downgrades only the certificate shown, which a remembered phone reports as a changed key.
6. **Nothing flows before the checks.** The media sockets drop RTP and RTCP until their keys are in, and the audio starts only after the RTP connection (and RTCP's) passed. Dropping or diverting the RTP DTLS so that only RTCP's finishes yields silence, not clear audio (tested by capture below).
7. **Remembered keys.** After a confirmed code, the far end must prove possession of its ML-DSA-65 key in every later handshake. Forging that needs breaking ML-DSA, quantum computer or not, so verification by memory is post-quantum too. The code binds both certificates (`fpC`, `fpS`), so confirming it vouches for exactly the key that is stored.
8. **The code itself uses no public-key cryptography**, only SHA-256, against which a quantum computer gains at most a square root (Grover). Its commitments need to bind for the length of a call.
9. **Nothing that stops a man in the middle rests on a curve.** The code is SHA-256 over the exporter and both fingerprints; remembered keys are only ever ML-DSA, matched by SHA-256 fingerprint. An attacker on today's curves gains nothing against a phone like this one: verified and remembered calls hold.

**What still rests on classical cryptography:**

- **A far end that is not a phone like this one** (a softphone, a browser, an older phone), or a phone whose `a=t48e2e-fingerprint` a server stripped, sees the phone's P-384 certificate and shows a classical one. Its key exchange can still be post-quantum, but "End to end, not verified" against it rests on P-384 (and on whatever the far end's certificate is) against anyone on the path but the server: a stopgap. Reading out the code is the only fix, and such a far end has none.
- **The server's TLS connection** (step 1) is quantum-safe only when the server's whole certificate chain is ML-DSA ([sip.md](sip.md#quantum-safe)); with SDES that connection carries the call's keys, which is why the rule is strict. End to end does not put its keys there.
- **The firmware itself** arrives over HTTPS whose certificate is classical; signing releases with ML-DSA is its own issue.

**Limits:** a careless "Confirm" without reading the code defeats it, as with ZRTP; so does confirming when one phone shows no code. A man in the middle on the first call of a pair who then never goes away is caught only by reading the code. The identity is the phone: a stolen phone carries its key.

## Background

This is ZRTP's design (RFC 6189) moved onto DTLS: its hash commitment, which stops the responder choosing its key after the initiator's, its short code, and its remembered secrets, here remembered keys, as the request was. The commitment is the scheme of Vaudenay's SAS-based authentication ("Secure Communications over Insecure Channels Based on Short Authenticated Strings", CRYPTO 2005) and of MANA IV (Laur and Nyberg): commit, then open, so that a k-bit code gives the attacker a 2^-k chance. ZRTP itself is not used: its library is unmaintained and would add about 1 MB (#77), and its key exchange is not post-quantum.

## Tests

`sip/test/e2e-test.sh` (in the build container, about 5 minutes). Kamailio on loopback relays the calls, and plays a hostile server in several ways: with `WITH_MITM` it sends alice's call to mallory, who calls bob as alice with alice's password and answers alice once bob answers; with `SINK_RTP` it points bob's RTP at a black hole ([`udpsink.py`](../sip/test/udpsink.py), which counts what arrives) and leaves RTCP alone; `NO_MUX` takes out rtcp-mux; `BAD_FP` changes the identity fingerprint. A misbehaving far end is bob with `t48e2e_test_attack` in his config. That, `t48e2e_verify_seconds` and `t48e2e_sas_seconds` exist only in the PC's build (`sip/build.sh` sets `T48E2E_TEST` for `TARGET=host`), and `t48-sip` takes them out of any config unless `T48_SIP_TEST` is set, as the test does. Each phone has its own identity key. The code and the key store are tested on their own first ([`e2e-unit.c`](../sip/test/e2e-unit.c)), with the P-384 key and its SHA-384 self-signature. The server's certificate chain is ML-DSA-65, as Quantum-safe only now needs ([sip.md](sip.md#quantum-safe)). Result on 2026-12-06, all passing, with the older phones of section 7 as stock baresip builds on OpenSSL 3.6 and 4.1, both of which took the P-384 certificate:

| Check | Result |
|---|---|
| The code on its own: two sides agree; with every answer lost; with half of all messages lost (1000 runs) | the same code; 1000 of 1000 finished |
| A nonce that does not open its commitment, a commitment that changes, messages relayed between legs, two sides that see different exporters or certificates | caught; no code |
| Mallory runs the exchange honestly on both legs, 2000 times | the two codes never matched |
| Identity key: made only when none is there, ML-DSA-65, self-signed, read back the same, file and folder root's alone; damaged or unreadable | refused, never replaced |
| Remembered keys: stored with their type and the date, a line from before dates read with none, a non-ML-DSA line not taken, replaced, a prefix of an address is not the address, the oldest dropped when full; forgotten one, forgotten all, the others kept; 1000 addresses of 255 characters, one found and forgotten | as said |
| A first call, `srtp=dtls` both ends | DTLS 1.3, X25519MLKEM768 both sides; each saw the other's ML-DSA identity; the same code; confirmed on both; tones both ways |
| The next call | verified by the remembered key on both sides at once |
| The list through `e2e_keys` and `e2e_identity`, then `e2e_forget` on alice only | alice lists bob's key and its date and her own identity; bob still has alice's; the next call is alice's first call, bob's remembered |
| `e2e_forget all` on both | both lists empty; the next call is a first call on both, and confirming remembers both again |
| 1000 addresses of 255 characters through `e2e_keys`, a page at a time | 10 pages of 100, total 1000; the control socket still answers; one 255-character address forgotten, 999 left |
| Mallory in the middle | both legs end to end; the codes differ; both sides warn the key changed; neither verified |
| The same with no remembered keys | the codes differ |
| Bob limited to DTLS 1.2 and classic groups (an OpenSSL config file), with no identity | DTLS 1.2 SRTP call, x25519, tones both ways |
| The same, alice `e2e` | refused, `DTLSv1.2`; alice never reported the audio secure |
| The same, but bob names an identity | refused, `not its identity` |
| Alice `verified`, a first call never confirmed (deadline 3 s in the test) | ended 3 s after the answer, `not verified` |
| Alice `verified`, a remembered key | verified at once; the call stays up |
| Alice as the ARM binary under qemu-arm | end to end, the same code, tones |
| Bob's ClientHello, sent as he answers and before alice has the answer (`first-hello`, first call, the next, ARM, and both older phones) | held, taken from bob's address and answered at once: none sent again. Before the fix, one every call, and the audio a second late |
| A stranger sends a ClientHello-like datagram to every port of alice's range from another address before bob answers | dropped; bob's own still taken at once, end to end, tones |
| The same with 9 datagrams, and with three of 6000 bytes | 8 held and the rest not, all of the stranger's dropped; at 16 KB bob's ClientHello still fits and is taken; the calls go through |
| Bob answers `setup:passive`, so alice is the DTLS client | alice drops all she held, and connects as the client: end to end, tones |
| Bob an older phone: main's baresip on OpenSSL 3.6 with baresip's `dtls_srtp` | DTLS 1.2 SRTP call, tones both ways; refused by `e2e` |
| The same built on OpenSSL 4.1 | DTLS 1.3 with X25519MLKEM768, shown the P-384 certificate, tones; no code, and confirm refused |
| Bob's RTP DTLS sent to the black hole, only RTCP's finishes | no side reports the audio secure; the black hole got bob's DTLS and no RTP or RTCP at all. The same test on the code before this check let 295 RTP packets through |
| The same with bob on DTLS 1.2 and alice `e2e` | refused on the RTCP connection, `DTLSv1.2`; nothing to the black hole |
| No rtcp-mux | two DTLS connections, both keyed; end to end, the same code, tones |
| Bob shows another (named) certificate on RTCP | refused, `certificate changed` |
| The identity fingerprint changed in the SDP | bob refuses, `certificate not in SDP` |
| Bob commits and never reveals: alice `e2e`; alice without the mode | ended, `code withheld`; a warning, confirm refused, the call stays |
| Bob changes his commitment, alice `e2e` | ended, `code mismatch` |
| Bob opens a second DTLS connection once keyed | not taken: RTP keyed once; the call and the code go on, tones |
| alice's `identity.pem` damaged, `e2e` and plain `srtp=dtls` | no call at all (bob never rang); the log says why |
| Bob names an identity and shows the P-384 certificate | refused, `not its identity` |
| No seeded generator (forced): alice `e2e` calling, bob `e2e` called | refused before ringing, both ways, `random seed not saved` |
| The same, alice plain `srtp=dtls` with no identity yet | no identity made; P-384 only, end to end, no code (`no random seed`), confirm refused, tones |
| The server strips the identity attribute and puts baresip's `dtls_srtp` (OpenSSL 4.1) in the middle, first call | alice: end to end with a classic certificate, no code, confirm refused (pinned: not detectable on first contact) |
| The same after the two had confirmed a code | both sides: key changed, no code, confirm refused |

The screens are tested in the simulator: [`shell/tests/sip/05-e2e-keys.script`](../shell/tests/sip/05-e2e-keys.script) and [`shell/tests/small/16-e2e-keys.script`](../shell/tests/small/16-e2e-keys.script) cover the list, the dates, `Not made yet`, both questions, the empty list, and 1000 long addresses on the T48S, on both models. The web setup page is in [`webconfig/tests/test_web.py`](../webconfig/tests/test_web.py): the list, the full fingerprint, the tick box, forgetting one and all, a hostile address shown as text and not forgotten by a GET, 150 long addresses in pages, and `No service`.

`sip/test/tls-test.sh` and `sip/test/call-test.sh` pass with this build (host, and ARM under qemu-arm); the DTLS-SRTP calls now use `t48e2e`. So does the shell's DTLS-SRTP scenario in `sip/test/phone-test.sh` (`28-srtp`).

**Tried on a T48S (2026-12-05)**: this build in `/data/local` on a T48S, its account on the test server over TLS ([sip-test-server.md](sip-test-server.md)) set to End to end, and the far end a baresip with `t48e2e` on a PC, on the test server as `tom`, also over TLS.

| Check | Result |
|---|---|
| The phone's identity key | made at the first start, ML-DSA-65, in under half a second |
| A call in from the PC, answered on the phone | DTLS 1.3, X25519MLKEM768, ML-DSA-65 certificates both ways; the same code on both (`nf8n`); End to end, not verified, the code and Confirm on the screen; audio both ways |
| Confirm on the phone's screen, and on the PC | End to end, verified; each remembered the other's ML-DSA key |
| A second call | verified at once by the remembered key, on both |
| The handshake, the phone as DTLS client | 65 to 71 ms from the PC's view, which is the phone's share (ML-KEM, ML-DSA verify and sign); the first ClientHello was lost, so the audio started about a second after the answer (fixed since: below) |

![On the T48S: the code and Confirm](img/e2e-on-phone-code.png) ![The next call, verified by the remembered key](img/e2e-on-phone-verified.png)

The phone was put back as it was afterwards.

**Time from the answer to secure audio (2026-12-05)**, before and after DTLS before the answer was held. Each side is timed from its own answer: the PC's 200 OK sent or received, the phone's from its control socket. Three calls each way, the far end the PC as above; the phone ran the branch's ARM baresip in place of its own.

| | Before | After |
|---|---|---|
| The PC calls, the phone answers (the PC is the DTLS server) | PC 1050 to 1070 ms, phone 1150 to 1300 ms | PC 160 to 240 ms, phone 250 to 350 ms |
| The phone calls, the PC answers (the phone is the DTLS server) | PC 1070 to 1110 ms, phone 1080 to 1120 ms | PC 80 to 90 ms, phone 42 to 43 ms |
| `e2e-test.sh`, on loopback, PC build both sides | 1000 ms | 3 to 6 ms |
| The same, alice the ARM binary under qemu-arm | 1040 to 1090 ms | 50 to 75 ms |

When the phone answers, its own handshake takes 220 to 320 ms rather than the 70 to 80 ms it takes when it calls: the answer is also when its screen and audio start, on the same processor.

## Cost

| | Before (OpenSSL 3.6, `dtls_srtp`) | Now (OpenSSL 4.1, `t48e2e`) |
|---|---|---|
| baresip, ARM, `sip/build.sh` (clang) | 3,815,584 bytes | 4,029,780 bytes |
| of which the module | 6.5 KB (`dtls_srtp`) | 20 KB (`t48e2e`) |
| baresip in the image (Buildroot, GCC) | 4,187,112 bytes | 4,459,768 bytes |
| `system.img` (squashfs, xz), held in RAM | 4,124,672 bytes | 4,218,880 bytes |

So OpenSSL 4.1 adds about 200 to 270 KB to the binary and 94 KB to the image, both built from main at 300f33c and this branch on 2026-12-05 (the image before the review fixes, which added 5 KB). Buildroot's OpenSSL package builds 4.1 with only its version and checksum changed, and the CA list is hashed with `openssl rehash`, as 4.x has no `c_rehash` ([`buildroot/build.sh`](../buildroot/build.sh)). Memory, the ARM binaries running natively on a Cortex-A72 (AArch32), two instances on loopback with a DTLS-SRTP account, 2026-12-05:

| | Resident, idle | Heap and stacks, idle | Resident, in a call | Heap and stacks, in a call |
|---|---|---|---|---|
| Before | 4.0 MB | 588 KB | 4.6 MB | 952 KB |
| Now (DTLS 1.3, X25519MLKEM768, ML-DSA-65) | 4.1 MB | 632 KB | 5.0 MB | 1068 KB |

About 120 KB more heap in a call. The handshake took 16 ms on a Cortex-A72 and about 70 ms on the T48S's ARM11 (above); qemu-arm is no guide. A call's audio waits for the handshake, which starts at the answer (DTLS before the answer, above). With rtcp-mux, now offered, there is one handshake a call; without it, two.

## What's next

1. Perhaps: a call with Firefox, which does DTLS 1.3 with ML-KEM but not the code, so it would show as end to end, not verified. It needs SIP over WebSocket on the test server.
