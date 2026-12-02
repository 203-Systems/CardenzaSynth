// The region the Learn site shows (the community popup): Vercel's country of the visitor.
// Visitors in mainland China reach this site through our Hong Kong edge (8.210.6.250, chosen by the
// 中国地区 line of 203.io's DNS): Vercel then sees that server (x-real-ip, which Vercel sets itself and a
// client cannot) in Hong Kong, so a request from it counts as China. The edge only relays; this file decides.
const RELAYS = new Set(['8.210.6.250']);

export default {
  fetch(request) {
    const relayed = RELAYS.has((request.headers.get('x-real-ip') || '').trim());
    const country = relayed ? 'CN' : request.headers.get('x-vercel-ip-country');
    const region = country === 'CN' ? 'china' : country ? 'international' : null;
    return Response.json({region}, {headers: {'Cache-Control': 'private, no-store'}});
  },
};
