// Offline probe for the Windows form. Only accepts the fixed dummy input.
import {createInterface} from 'node:readline';
const input = createInterface({input:process.stdin});
input.once('line', line => {
  const cfg = JSON.parse(line);
  if (cfg.appId !== '1234567' || cfg.appSecret !== 'test-material') process.exit(1);
  if (cfg.address !== '' && cfg.address !== 'simulated-owner') process.exit(1);
  console.log('online');
  if (cfg.address === 'simulated-owner') {
    console.log('paired');
    console.log('pushReady');
    return;
  }
  console.log('pin 12345678');
});
