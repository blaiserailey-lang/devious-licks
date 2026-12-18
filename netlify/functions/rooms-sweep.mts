// Deletes online-play rooms that have run out (they last 15 minutes).
import { getStore } from '@netlify/blobs';
import type { Config } from '@netlify/functions';
import { sweep } from '../rooms-core.mjs';

export default async () => {
  const removed = await sweep(getStore('netplay-rooms'));
  console.log(`rooms-sweep: removed ${removed} old room(s)`);
};

export const config: Config = {
  schedule: '17 * * * *', // every hour, at 17 minutes past (UTC)
};
