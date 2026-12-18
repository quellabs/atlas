<?php
/*
 * A manager for Atlas that runs jobs, each of them once: examples/batch.py, in PHP.
 *
 *     atlas manager --create-config batch
 *     php batch.php batch jobs.json results.txt
 *
 * The first makes the folder batch: the manager's certificate, and its config.json with its ID and the
 * master it reaches, 127.0.0.1:7401 until you change it. The second runs the manager with that folder. It talks to the master's API
 * (docs/managers.md) over HTTPS, and is started and stopped however you like: Atlas does not. With
 * atlas dev, which has no certificates, a folder with only {"id": "batch"} in its config.json will do.
 *
 * jobs.json is a list of them. Each is a task as in docs/managers.md, without a node:
 *
 *     [{ "id": "job-1", "image": "busybox", "args": ["echo", "hello"], "cpu": 0.5, "memory": 67108864 }]
 *
 * results.txt says where each job was started, and how it ended. It can be stopped and started at any
 * time. In cluster.json in the folder it keeps where all masters are, as one of them said, so that it
 * finds the leader also while the master in config.json is down. After the masters have lost everything (docs/recovery.md), a job whose container is gone is
 * written down as absent: how it ended is not known, so it is not run again. To run it again anyway,
 * delete its lines.
 *
 * It needs PHP 8.1 or later, with the openssl extension, and nothing else: HTTP is PHP's own https://
 * stream wrapper, from which the stream of events is read line by line as it comes.
 */

declare(strict_types=1);

const PATH           = '/api/v1/manager';
const MASTER_NAME    = 'atlas-master';   // in every master's certificate, whatever its address
const DEFAULT_MASTER = '127.0.0.1:7401';
const SILENCE        = 45;               // seconds; the master sends something every 15
const MASTERS_PATH   = '/api/v1/masters';
const REFRESH        = 600;              // seconds; how often it asks where the masters are again

/** The connection to a master was lost, or the master ended the stream. */
final class Lost extends Exception
{
}

function say(string $message): void
{
    fwrite(STDERR, $message . "\n");
}

function fail(string $message): never
{
    say($message);
    exit(1);
}

// ---- HTTP ----

/** A response of a master, whose body is read as it comes: with PHP's https:// stream wrapper. */
final class Response
{
    /** @param resource $stream */
    private function __construct(private $stream, public readonly int $status, private array $headers)
    {
    }

    /** Sends a subscription or a call to a master; returns the response, still open. */
    public static function post(string $addr, ?array $tls, array $body, array $headers, int $timeout): self
    {
        return self::send($addr, $tls, 'POST', PATH, $body, $headers, $timeout);
    }

    /** Sends a request to a master; returns the response, still open. */
    public static function send(string $addr, ?array $tls, string $method, string $path, ?array $body, array $headers, int $timeout): self
    {
        $fields = ['Content-Type: application/json', 'Connection: close'];
        foreach ($headers as $name => $value) {
            $fields[] = "$name: $value";
        }
        $context = stream_context_create([
            'http' => [
                'method'           => $method,
                'header'           => implode("\r\n", $fields),
                'content'          => $body === null ? '' : json_encode($body, JSON_UNESCAPED_SLASHES | JSON_THROW_ON_ERROR),
                'protocol_version' => 1.1,   // so that the stream's chunks are decoded
                'follow_location'  => 0,     // a redirect to the leader is ours to follow
                'ignore_errors'    => true,  // a refusal has a body too
                'timeout'          => $timeout,
            ],
            'ssl'  => $tls ?? [],
        ]);

        $stream = @fopen(($tls ? 'https' : 'http') . "://$addr" . $path, 'r', false, $context);
        if (!$stream) {
            throw new Lost("cannot reach $addr: " . (error_get_last()['message'] ?? 'no answer'));
        }
        // PHP fills a whole chunk of the stream before it decodes any of it, so an event could wait
        // for the next one. Read in pieces of a byte, each line comes as soon as it is sent.
        stream_set_chunk_size($stream, 1);

        $lines  = stream_get_meta_data($stream)['wrapper_data'];
        $status = (int)(explode(' ', $lines[0] ?? '', 3)[1] ?? 0);
        $fields = [];
        foreach (array_slice($lines, 1) as $line) {
            [$name, $value]                  = explode(':', $line, 2) + [1 => ''];
            $fields[strtolower(trim($name))] = trim($value);
        }
        return new self($stream, $status, $fields);
    }

    public function header(string $name): ?string
    {
        return $this->headers[strtolower($name)] ?? null;
    }

    /** The whole body. */
    public function body(): string
    {
        $body = stream_get_contents($this->stream);
        if ($body === false || $this->timedOut()) {
            throw new Lost('the master has been silent');
        }
        return $body;
    }

    /** The lines of the body, as they come: the events of a stream. It ends when the connection does. */
    public function lines(): Generator
    {
        while (($line = fgets($this->stream)) !== false) {
            if (trim($line) !== '') {
                yield $line;
            }
        }
        if ($this->timedOut()) {
            throw new Lost('the master has been silent');
        }
    }

    public function close(): void
    {
        fclose($this->stream);
    }

    private function timedOut(): bool
    {
        return stream_get_meta_data($this->stream)['timed_out'];
    }
}

// ---- the manager ----

final class Batch
{
    private array $config;       // config.json
    private string $me;
    private ?array $tls = null;  // without "tls", plain HTTP, which a master takes only on its own machine (atlas dev)
    private array $jobs = [];    // ID -> the job, as an object, so that its JSON stays as it was
    /** @var resource */
    private $results;
    private array $done      = [];  // jobs that have ended, as keys
    private array $startedOn = [];  // job -> node, for every job that was started

    private int $epoch        = 0;     // of this instance; kept when it subscribes again
    private ?string $leader   = null;  // the API address of the master that leads
    private string $clusterFile;       // cluster.json, where it keeps where the masters are
    private array $masters    = [];    // their API addresses, as one of them said last
    private float $asked      = 0;     // when it last asked where the masters are
    private ?string $stream   = null;  // the ID of our subscription, which calls name
    private bool $ready       = false; // we know everything about the cluster
    private bool $recovering  = false; // claims are refused until the recovery is done
    private array $nodes      = [];    // where there may be room
    private array $listed     = [];    // our tasks that the cluster knows of, as keys
    private ?array $claim     = null;  // the job and node that we wait for an answer about
    private int $claims       = 0;     // the last claim's ID: a number, new for each claim of this instance

    public function __construct(string $folder, string $jobs, string $results)
    {
        $config       = json_decode(file_get_contents("$folder/config.json"), true, flags: JSON_THROW_ON_ERROR);
        $this->config = $config;
        $this->me     = $config['id'];

        $this->clusterFile = "$folder/cluster.json";
        $kept              = is_file($this->clusterFile) ? json_decode((string)file_get_contents($this->clusterFile), true) : null;
        $this->masters     = is_array($kept['masters'] ?? null) ? $kept['masters'] : [];
        if (isset($config['tls'])) {
            $certs     = "$folder/{$config['tls']}";
            $this->tls = [
                'cafile'            => "$certs/ca.pem",
                'local_cert'        => "$certs/cert.pem",
                'local_pk'          => "$certs/key.pem",
                'peer_name'         => MASTER_NAME,
                'verify_peer'       => true,
                'verify_peer_name'  => true,
                'allow_self_signed' => false,
            ];
        }

        foreach (json_decode(file_get_contents($jobs), false, flags: JSON_THROW_ON_ERROR) as $job) {
            $this->jobs[$job->id] = $job;
        }
        $this->results = fopen($results, 'a+');
        rewind($this->results);
        while (($line = fgets($this->results)) !== false) {
            $words = preg_split('/\s+/', trim($line));
            if ($words[0] === '') {
                continue;
            }
            if ($words[1] === 'started') {
                $this->startedOn[$words[0]] = $words[2];
            } else {
                $this->done[$words[0]] = true;
            }
        }
    }

    public function run(): void
    {
        while (true) {
            $response = null;
            try {
                $response = $this->subscribe();
                if ($response && $this->follow($response)) {
                    return;
                }
                if ($response) {
                    say('the master ended the stream; subscribing again');
                }
            } catch (Lost $e) {
                say("lost the master: {$e->getMessage()}; subscribing again");
            } finally {
                $response?->close();
            }
            sleep(2);
        }
    }

    // ---- talking to the master ----

    /** The code and message of a refusal: {"error": {"code", "message"}}. */
    private static function errorOf(Response $response): array
    {
        $error = json_decode($response->body(), true)['error'] ?? null;
        if (!is_array($error)) {
            return ['', "the master answered {$response->status}"];
        }
        return [$error['code'] ?? '', $error['message'] ?? ''];
    }

    /** The masters to try, in turn: the leader it was with, the one in config.json, then the others. */
    private function candidates(): array
    {
        $given = $this->config['master'] ?? DEFAULT_MASTER;
        return array_values(array_unique(array_filter([$this->leader, $given, ...$this->masters])));
    }

    /**
     * Asks the leader where all masters are, and keeps that if it is new. Not hearing is no harm: the
     * list from before still holds.
     */
    private function askMasters(): void
    {
        $this->asked = microtime(true);
        try {
            $response = Response::send($this->leader, $this->tls, 'GET', MASTERS_PATH, null, [], 10);
            $now      = $response->status === 200 ? (json_decode($response->body(), true)['masters'] ?? null) : null;
            $response->close();
        } catch (Lost) {
            return;
        }
        if (!is_array($now) || !$now || $now === $this->masters) {
            return;
        }

        $this->masters = $now;
        file_put_contents("{$this->clusterFile}.new", json_encode(['masters' => $now], JSON_UNESCAPED_SLASHES));
        rename("{$this->clusterFile}.new", $this->clusterFile);
    }

    /** Subscribes at a master, which sends us on to the leader. Returns the response, and the address that gave it. */
    private function subscribeAt(string $addr): array
    {
        $body = ['id' => $this->me, 'standby' => true] + ($this->epoch ? ['epoch' => $this->epoch] : []);
        for ($i = 0; $i < 4; $i++) {
            $response = Response::post($addr, $this->tls, ['subscribe' => $body], [], SILENCE);
            if ($response->status !== 307) {
                break;
            }
            $addr = explode('/', explode('//', (string)$response->header('location'), 2)[1], 2)[0];
            $response->close();
        }
        return [$response, $addr];
    }

    /**
     * Subscribes at the first master that answers, one that was removed from the cluster aside.
     * Returns the stream, or null to try again later.
     */
    private function subscribe(): ?Response
    {
        $response = null;
        foreach ($this->candidates() as $addr) {
            try {
                [$response, $addr] = $this->subscribeAt($addr);
            } catch (Lost $e) {
                say($e->getMessage());
                $response = null;
                continue;
            }
            if ($response->status !== 410) {
                break;
            }
            say("the master at $addr was removed from the cluster");
            $response->close();
            $response = null;
        }
        if (!$response) {
            return null;
        }

        $this->leader = $addr;
        if ($response->status === 200) {
            return $response;
        }

        [$code, $message] = self::errorOf($response);
        $response->close();
        if ($code === 'busy') {
            say('another instance of this manager is active; standing by');
        } elseif ($code === 'fenced' || $code === 'denied') {
            fail("the master refused this manager: $message");
        } else {
            say("the master refused this manager: $message; trying again");
        }
        return null;
    }

    /**
     * Sends a call. What becomes of it comes on the stream; returns the code and message if it is
     * refused at once, or null.
     */
    private function call(array $body): ?array
    {
        try {
            $response = Response::post($this->leader, $this->tls, $body, ['Atlas-Stream-Id' => $this->stream], 10);
        } catch (Lost $e) {
            return ['lost', $e->getMessage()]; // the stream will end too
        }
        try {
            if ($response->status === 202) {
                $response->body();
                return null;
            }
            return self::errorOf($response);
        } catch (Lost $e) {
            return ['lost', $e->getMessage()];
        } finally {
            $response->close();
        }
    }

    // ---- the jobs ----

    /** Writes a line to results.txt, and makes sure that it stays there. */
    private function write(string ...$words): void
    {
        fwrite($this->results, implode(' ', $words) . "\n");
        fflush($this->results);
        fsync($this->results);
    }

    /** Writes down how a job ended. Only then may the cluster forget it. */
    private function record(array $task): void
    {
        if (isset($this->jobs[$task['id']]) && !isset($this->done[$task['id']])) {
            $this->write($task['id'], $task['state'], (string)($task['exit_code'] ?? ''));
            $this->done[$task['id']] = true;
        }
        $this->call(['seen' => $task['id']]);
    }

    /**
     * Looks for jobs that were started, but that the cluster does not know of. Only after the masters
     * have lost everything can there be any. While their node is not up they are unknown, and may
     * still come back. Once it is up, they are absent: the container is gone.
     */
    private function checkMissing(): void
    {
        foreach ($this->startedOn as $job => $node) {
            $job = (string)$job;
            if (isset($this->done[$job]) || isset($this->listed[$job]) || ($this->nodes[$node]['status'] ?? null) !== 'up') {
                continue;
            }
            $this->write($job, 'absent');
            $this->done[$job] = true;
            say("$job: its container on $node is gone, and how it ended is not known; it is not run again");
        }
    }

    /** Claims a place for the next job, on the node with the most free memory. */
    private function startNext(): void
    {
        foreach ($this->jobs as $id => $job) {
            $id = (string)$id;
            if (isset($this->done[$id]) || isset($this->startedOn[$id])) {
                continue;
            }
            $best = null;
            foreach ($this->nodes as $n) {
                $fits = $n['status'] === 'up' && $n['free']['cpu'] >= $job->cpu && $n['free']['memory'] >= $job->memory;
                if ($fits && ($best === null || $n['free']['memory'] > $best['free']['memory'])) {
                    $best = $n;
                }
            }
            if ($best === null) {
                continue;
            }

            $task         = clone $job;
            $task->node   = $best['id'];
            $this->claims++;
            $this->claim  = [$id, $best['id']];
            $refused      = $this->call(['claim' => ['id' => $this->claims, 'tasks' => [$task]]]);
            if ($refused && $refused[0] === 'invalid') { // trying again will not help
                fail("$id: {$refused[1]}");
            }
            if ($refused) {
                $this->claim = null; // it is tried again when something changes
            }
            return;
        }
    }

    /** Handles the answer to our claim. */
    private function answered(array $answer): void
    {
        if (!$this->claim || $answer['id'] !== $this->claims) {
            return;
        }
        [$job, $node] = $this->claim;
        $this->claim  = null;
        if ($answer['accepted']) {
            $this->write($job, 'started', $node);
            $this->startedOn[$job] = $node;
        } elseif ($answer['reason'] === 'recovering') { // the cluster says when it is done
            $this->recovering = true;
        } elseif ($answer['reason'] === 'invalid' || $answer['reason'] === 'exists') { // trying again will not help
            fail("$job: {$answer['message']}");
        } else {
            unset($this->nodes[$node]); // until something changes there
        }
    }

    /** Handles an event of the stream. Returns false once every job has ended. */
    private function handle(string $kind, mixed $value): bool
    {
        switch ($kind) {
            case 'subscribed': // everything follows, also after a lost connection
                $this->stream     = $value['stream'];
                $this->epoch      = $value['epoch'];
                $this->ready      = $this->recovering = false;
                $this->nodes      = $this->listed = [];
                $this->claim      = null;
                say("subscribed at {$this->leader}");
                $this->askMasters();
                break;
            case 'error': // the last event of the stream
                if ($value['code'] === 'fenced' || $value['code'] === 'denied') {
                    fail("the master ended the stream: {$value['message']}");
                }
                throw new Lost($value['message']);
            case 'ready':
                $this->ready = true;
                break;
            case 'recovery':
                $this->recovering = $value['state'] === 'recovering';
                break;
            case 'node':
                $this->nodes[$value['id']] = $value;
                break;
            case 'task':
                if ($value['owner'] !== $this->me) {
                    break;
                }
                $this->listed[$value['id']] = true;
                $this->startedOn[$value['id']] ??= $value['node'];
                if ($value['ended']) {
                    $this->record($value);
                }
                break;
            case 'claim':
                $this->answered($value);
                break;
            case 'heartbeat':
                if (microtime(true) - $this->asked > REFRESH) {
                    $this->askMasters();
                }
                break;
        }

        if ($this->ready) {
            $this->checkMissing();
        }
        if ($this->ready && !array_diff_key($this->jobs, $this->done)) {
            return false;
        }
        if ($this->ready && !$this->claim && !$this->recovering) {
            $this->startNext();
        }
        return true;
    }

    /** Reads the stream until every job has ended. Returns false if it ends before that. */
    private function follow(Response $response): bool
    {
        foreach ($response->lines() as $line) {
            $event = json_decode($line, true, flags: JSON_THROW_ON_ERROR);
            $kind  = array_key_first($event);
            if (!$this->handle($kind, $event[$kind])) {
                return true;
            }
        }
        return false;
    }
}

if ($argc !== 4) {
    fail("usage: php batch.php FOLDER JOBS.json RESULTS.txt");
}
(new Batch($argv[1], $argv[2], $argv[3]))->run();
