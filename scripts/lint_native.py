"""Fast source guards for native RTC regressions. Blood tests check behaviour."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INBOX, HOST, DELIVERY = tuple(
    ROOT / 'runtime' / f'{name}.blood' for name in ('native_inbox', 'host', 'native_delivery')
)

PARTICIPANT = ROOT / 'runtime/native_participant.blood'
DISPATCH = ROOT / 'runtime/dispatch.blood'
SDP = ROOT / 'runtime/sdp.blood'
WEBRTC = ROOT / 'runtime/c/bk_webrtc.c'
FILES = (INBOX, HOST, DELIVERY, PARTICIPANT, DISPATCH, SDP, WEBRTC)

# Ignore comments and string contents, preserve line numbers for CI diagnostics.
NOISE = re.compile(r'//[^\n]*|"(?:\\.|[^"\\])*"|/\*.*?\*/', re.S)


def function(source, name):
    match = re.search(rf'\bfn\s+{name}\s*\(', source)
    if not match:
        return 1, ''
    end = re.search(r'\bfn\s+', source[match.end():])
    stop = match.end() + end.start() if end else len(source)
    return source.count('\n', 0, match.start()) + 1, ''.join(source[match.end():stop].split())


def rejects(body, condition):
    """Look for an unconditional rejection, including a guard with several disjuncts."""
    return any(condition in expr.split('||')
               for expr in re.findall(r'if([^{}]+)\{return\.None\}', body))


def lint(sources):
    clean = {p: NOISE.sub(lambda m: '\n' * m[0].count('\n') + ' ', text)
             for p, text in sources.items()}
    line, claim = function(clean[DISPATCH], r'DispatchRegistry\.claim_pending_job_except')
    if 'offers[j].job.agent_name==agent_name' not in claim.partition('offers[j].claimed=true')[0]:
        yield DISPATCH, line, 'BK011', 'Route a pending job only to the requested agent'

    line, handler = function(clean[HOST], 'handle_agent_proto_message')
    if 'if!avail.available{release_to_standby(' not in handler:
        yield HOST, line, 'BK012', 'Let a standby worker claim a declined offer'

    line, join = function(clean[HOST], 'init_rtc_proto_session')
    if 'ifd.conns[idx].pub_rtc.is_none()||d.conns[idx].sub_rtc.is_none(){evict_conn(' not in join:
        yield HOST, line, 'BK013', 'Refuse a join if either peer connection failed'

    advertised = re.findall(r'a=max-message-size:([^\\"]+)', sources[SDP])
    if (advertised != ['${MAX_DATA_MESSAGE}'] * 2
            or not re.search(r'^#define\s+BK_DC_MAX_MSG\s+16384$', clean[WEBRTC], re.M)
            or 'constMAX_DATA_MESSAGE:u64=16_384' not in ''.join(clean[DELIVERY].split())):
        yield SDP, 1, 'BK014', 'Match both SDP message limits to the native data queue'

    line, deliver = function(clean[HOST], 'deliver_data')
    if 'ifdata.len()>MAX_DATA_MESSAGE{return!reliable}' not in deliver.partition('queue.push(')[0]:
        yield HOST, line, 'BK019', 'Reject oversized encoded data before it can block every subsequent send'

    enable = clean[WEBRTC].partition('int32_t bk_webrtc_enable_sctp(')[2].partition('\n}')[0]
    if 'pthread_once(&g_sctp_once,bk_sctp_init);' not in ''.join(enable.split()).partition('s->sctp_enabled=1;')[0]:
        yield WEBRTC, 1, 'BK020', 'Initialize SCTP once before exposing an enabled channel'

    line, pump = function(clean[HOST], 'pump_webrtc_and_agents')
    if 'parse_negotiated_rtp(' not in pump.partition('observe_rtp(')[0]:
        yield HOST, line, 'BK021', 'Match incoming RTP against negotiated payload types before tracking packets'

    line, step = function(clean[HOST], r'BloodKitDaemon\.step_with_replies')
    before, poll, _ = step.partition('NativeNet.poll_fds(')
    for peer in ('ps', 'ss'):
        if not poll or (f'letfd=NativeWebRtc.tcp_poll_fd({peer}.handle)'
                        'iffd>=0{fds.push(fd)interest.push(NET_READ)}' not in before):
            yield HOST, line, 'BK022', 'Poll both TCP peers for media and acknowledgements before waiting'
            break

    create = clean[WEBRTC].partition('uint64_t bk_webrtc_create(')[2].partition('\n}')[0]
    if not create or re.search(r'\bjuice_get_local_description\s*\(\s*s->ice\b', create):
        yield WEBRTC, 1, 'BK025', 'Let the first offer determine the ICE role before reading the local SDP'

    transport = ''.join(clean[WEBRTC].split())
    drive = transport.partition('staticint32_tdrive_dtls_locked(')[2]
    if ('if(waiting_for_client_route(s))return1;' not in drive.partition('SSL_do_handshake(')[0]
            or 'if(!s->dtls_ready&&waiting_for_client_route(s))return0;' not in transport):
        yield WEBRTC, 1, 'BK023', 'Wait for the client route before starting DTLS or buffering records'

    if 'BIO_set_callback_ex(s->wbio,keep_dtls_datagrams);' not in transport:
        yield WEBRTC, 1, 'BK024', 'Keep outbound DTLS datagram boundaries on the memory BIO'

    for fn in ('flush_tcp_locked', 'send_wire_locked'):
        body = clean[WEBRTC].partition('static int ' + fn + '(')[2].partition('\n}')[0]
        if not body or re.search(r'\b(poll|write_all_fd)\s*\(', body):
            yield WEBRTC, 1, 'BK015', 'Never wait for a slow socket on the shared ICE-TCP send path'

    # Keep only the literal agent states the browser understands.
    profile = NOISE.sub(lambda m: m[0] if m[0] in ('"lk.agent.state"', '"listening"', '"speaking"')
                        else '\n' * m[0].count('\n') + ' ', sources[PARTICIPANT])
    line, participant = function(profile, 'native_participant_info')
    if '("lk.agent.state","listening")' not in participant:
        yield PARTICIPANT, line, 'BK010', 'Signal native Demo readiness before the widget enables input'

    # Initial readiness is overwritten when the SDK completes its handshake.
    # Audio alone left Aux's client stuck at Ready after a spoken greeting.
    line, playback = function(profile, r'BloodKitDaemon\.native_playback')
    _, turn = function(clean[PARTICIPANT], r'BloodKitDaemon\.sync_native_participants')
    _, settle = function(clean[DELIVERY], r'BloodKitDaemon\.deliver_native_audio')
    if ('("lk.agent.state","speaking")' not in playback
            or 'send_signal_response(' not in playback
            or 'audible_until_ms=now_ms+' not in settle
            or 'd.native_playback(active,now_ms)' not in turn):
        yield PARTICIPANT, line, 'BK017', 'Signal speaking and listening when native audio starts and stops'


    line, listener = function(clean[INBOX], 'native_listener')
    guards = listener.partition('return.Some(')[0]
    if not rejects(guards, '!c.proto_mode'):
        yield INBOX, line, 'BK001', 'Reject non-protobuf visitors before binding an inbox'
    if not rejects(guards, '!room.participants.contains(c.identity)'):
        yield INBOX, line, 'BK002', 'Check current room membership before accepting input'

    line, audio = function(clean[INBOX], 'receive_native_audio')
    before_queue = audio.partition('native_inbox_slot(')[0]
    if ('ifd.conns[visitor].published_tracks.is_empty(){return}' not in before_queue
            or 'fortrackind.conns[visitor].published_tracks{iftrack.source!=MICROPHONE_SOURCE{return}' not in before_queue):
        yield INBOX, line, 'BK003', 'Require declared microphone-only audio before queuing RTP'

    line, pump = function(clean[HOST], 'pump_webrtc_and_agents')
    _, found, loss = pump.partition('ifnative_overflow||(ps.dc_state()&8)!=0{')
    prefix, rejoin, _ = loss.partition('require_rejoin(mutd,i)')
    marked = re.search(r'iflisteneris\.Some\(\w+\)\{[^{}]*native_inbox_slot\([^{}]*'
                       r'\.native_inboxes\[\w+\]\.input=\.Overflowed\}', prefix)
    if not (found and rejoin and marked):
        yield HOST, line, 'BK004', 'Report reliable transport loss to the native inbox before rejoin'

    line, delivery = function(clean[DELIVERY], 'deliver_replies')
    if (delivery.count('.deliver_native_data(') != 1 or delivery.count('.deliver_native_audio(') != 1
            or 'letstale=reply.visitor_sid.is_empty()||reply.visitor_sid!=native_visitor_sid(d,reply.job.job.dispatch_id)' not in delivery
            or 'ifstale{.NotHeld}else{d.deliver_native_data(' not in delivery
            or 'ifstale{.Some(.NotHeld)}else{.Some(d.deliver_native_audio(' not in delivery):
        yield DELIVERY, line, 'BK005', 'Bind both chat and speech to the original visitor session'


if __name__ == '__main__':
    errors = list(lint({p: p.read_text() for p in FILES}))
    for path, line, code, message in errors:
        print(f'{path.relative_to(ROOT)}:{line}: {code} {message}', file=sys.stderr)
    sys.exit(bool(errors))
