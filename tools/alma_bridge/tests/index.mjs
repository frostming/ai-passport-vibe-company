// Entry point for `node --test tools/alma_bridge/tests/`. Node 22 resolves a
// directory argument through package.json "main", so this file loads every
// suite. Running the *.test.mjs files directly works too.

import './framing.test.mjs';
import './sanitize.test.mjs';
import './answers.test.mjs';
import './state.test.mjs';
import './adpcm.test.mjs';
import './devices.test.mjs';
import './ble_helper.test.mjs';
import './transport_ble.test.mjs';
import './asr.test.mjs';
import './alma_client.test.mjs';
import './t3_client.test.mjs';
import './integration.test.mjs';
