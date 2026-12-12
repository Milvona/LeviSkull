# Vanilla client acceptance: full-skin heads, armor stands and item frames

Use a disposable BDS 1.26.60.6 (protocol 2225) server with the release loader recorded in `manifest.json`. Keep it under `../LeviSkull-local/qa/server`, not inside the source checkout. Use an allowlisted test account and a fresh world, not a live world or live inventory. Headless `scripts/smoke_server.py` confirms native packet decoding and database integrity; it does not establish that a real client rendered any head.

1. Join with a stock Bedrock 26.60 client without the optional pack. On a test account with a classic skin, use `/sk bedrock` and `/sk java <known-public-account>` or `/sk texture <known-hash>` for a current 64×64 Java skin. Compare front/back, hat layer, size, and whether the body flashes on first visibility. Check floor, walls, chunk leave/re-entry, and disconnect/reconnect. An old-tag item, if already in the test inventory, should remain vanilla even if the old SQLite file is present beside the new DB. Do not infer a visual result solely from command success.

   - With a free hotbar slot, issue `/sk bedrock`, `/sk java <known-public-account>` and, on a Persona test profile, `/sk avatar give`. At each receipt the item must already be in the client inventory without a vanilla `/give`, reconnect or slot change. Fill every inventory slot with a different item type from the head and check that issuing a head reports a full inventory and leaves the existing stacks unchanged.
   - With two allowlisted accounts, request the same Java head before the lookup finishes. Keep one inventory full. Only the other player should receive the head and an immediate inventory update. Repeat with one requester disconnecting before delivery; no item should be granted to the disconnected account on rejoin. If offline Bedrock lookup is enabled, repeat with differently capitalized spellings of the same offline gamertag and check each item's title.
   - Start a Persona preview, switch forms where available and clear it. Check that the prior actor and player-list entry are removed and do not reappear on the next refresh.
   - Place, equip or frame a head made from a transparent 128×128 classic skin. The original transparency is intentional. A placed head can show the vanilla Steve block through transparent pixels; do not treat that as a rendering defect.

2. On an unused test platform, stage the six support blocks first, then the corresponding frames as in the table. `frame` and `glow_frame` should both be covered. For example, north-facing: `setblock 108 73 100 minecraft:frame ["facing_direction"=2,"item_frame_map_bit"=false,"item_frame_photo_bit"=false]`. Leaf blocks and fluids are not test supports.

| Face | Frame position | Stone support position |
| --- | --- | --- |
| 0 Down | `100 73 100` | `100 74 100` |
| 1 Up | `104 73 100` | `104 72 100` |
| 2 North | `108 73 100` | `108 73 101` |
| 3 South | `112 73 100` | `112 73 99` |
| 4 West | `116 73 100` | `117 73 100` |
| 5 East | `120 73 100` | `119 73 100` |

3. Use the head on an empty frame. After the initial reveal, verify it is centered, smaller than a floor head, and not doubled by a visible vanilla skull item. Set an ordinary item in a nearby control frame; it should remain unmodified. Use the filled head frame again with empty hand for each of its eight 45-degree steps, verifying turn sense and pivot (including floor and ceiling), then punch out the display and verify immediate cleanup and intact item NBT by re-inserting the recovered item. Break a frame containing a head and separately break its support.
4. Populate a frame, walk out of its range and back, move to a different dimension, and repeat after a graceful restart. The item should persist as vanilla frame data, not as a new `heads` placement row in SQLite. Record at least a screenshot before and after rotation and removal, plus server logs for connect and restart. If using the pack, repeat enough controls to distinguish client pack behavior from the stock animation path.

## Armor stands

1. Equip a standard upright stand with a complete Java, classic Bedrock or Persona head, plus a different item in another armor slot. Check the custom head from front and back with two stock clients (including one that approaches after equip). Wait for its initial reveal; the ordinary helmet should not remain doubled and the other slot must stay visible.
2. In the disposable test world, use redstone strengths 0–12 to test all 13 stand poses, comparing with an adjacent vanilla control stand. Change the pose rapidly, hit the stand without breaking it, and move or turn it (including a piston or command reposition). Verify the head follows motion, pose and hurt wiggle without lingering at the old location.
3. Replace or remove the head, break the carrier, leave render distance, change dimensions and restart. Check both views for cleanup, intact native drops and restored display after re-entry. Use an ordinary item, offline model head or unsupported stand scale as a control: the native item should remain visible.
