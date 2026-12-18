// The room-code service for online play. The logic is in ../rooms-core.mjs.
import { getStore } from '@netlify/blobs';
import type { Config, Context } from '@netlify/functions';
import { handle } from '../rooms-core.mjs';

export default async (req: Request, _context: Context) => {
  try {
    return await handle(req, { store: getStore('netplay-rooms') });
  } catch (err) {
    console.error('rooms:', err);
    return new Response(JSON.stringify({ error: 'server', message: 'The room service had a problem. Try again in a moment.' }), {
      status: 500,
      headers: { 'content-type': 'application/json' },
    });
  }
};

export const config: Config = {
  path: ['/api/rooms', '/api/rooms/:code', '/api/rooms/:code/join'],
  method: ['GET', 'POST', 'DELETE'],
  // A host asks about its room every two seconds while it waits.
  rateLimit: { windowLimit: 120, windowSize: 60, aggregateBy: ['ip', 'domain'] },
};
