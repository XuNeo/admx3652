export const GAIN = ['x1', 'x0.1', 'x10'] as const;
export type Gain = (typeof GAIN)[number] | 'auto';
export type ConfigInput = {
  channels: number; rate_mhz: number; ch0_gain: Gain; ch1_gain: Gain;
  auto_zero: boolean; pre_charge: boolean; dac_code: number; raw: boolean;
};
export type Config = Omit<ConfigInput, 'ch0_gain' | 'ch1_gain'> & {
  generation: number; running: boolean; period_ns: number;
  ch0_gain: number; ch1_gain: number; ch0_auto_gain: boolean; ch1_auto_gain: boolean;
};
export type Job = {
  id: string; status: 'queued' | 'running' | 'succeeded' | 'failed'; kind: string;
  stage: string; elapsed_s: number; result: unknown; error: string | null; saved: boolean | null;
};
export type State = {
  state: 'offline' | 'idle' | 'measuring' | 'paused' | 'calibrating' | 'error';
  device: string | null; baud: number; config: Config | null; requested_config: ConfigInput | null;
  record_id: string | null; received: number; committed: number;
  quality: Record<'bad_frames' | 'gaps' | 'missing' | 'out_of_order' | 'unknown_config' | 'app_dropped', number>;
  storage: { directory: string; free_bytes: number }; control_owner: string | null;
  job: Job | null; error: string | null;
};
export type Action = { action: 'start' | 'pause' | 'resume' | 'finish' | 'configure'; name?: string; config?: ConfigInput };
export type CalibrationAction = {
  action: 'external' | 'self' | 'clear_external' | 'delete_external' | 'clear_self' | 'refresh';
  channel: number; gain?: number; reference_uv?: number; rate_mhz?: number;
  all_rates?: boolean; slot?: number; inl_only?: boolean;
};
export type External = {
  channel: number; gain: number; zero_ready: boolean; valid: boolean; zero_code: number;
  reference_code: number; reference_uv: number; az_code: number;
  points: { slot: number; code: number; uv: number }[];
};
export type SelfCal = { channel: number; rate_mhz: number; fp: number | string; valid: boolean; points: [number, number][] };
export type Calibration = { external: External[]; self: SelfCal[]; rates: [number, number][]; updated_ns: number | null; error: string | null };
export type Recording = { id: string; name: string; created_ns: number; status: string; records: number; bytes: number };
export type Metadata = Partial<Recording> & {
  display_end?: number; display_start?: number; epochs?: unknown; segments?: unknown;
  configs?: unknown; metadata_complete?: boolean;
  metadata?: { calibration?: { source?: 'cached' | 'not_read'; updated_ns?: number | null } };
};
export type Range = { start: number; end: number };
export type ParamValue = number | string | boolean;
export type Extension = { id: string; version: string; name: string; unit: string; parameters: Record<string, {
  type: 'number' | 'integer' | 'string' | 'boolean'; required?: boolean; default?: ParamValue;
}> };
export type Transform = { id: string; version?: string; parameters?: Record<string, ParamValue>; unit?: string };
export type View = Range & { pixels: number; channels: number[]; transform: Transform };
export type Segment = { epoch: number; segment: number; x: number[]; y: number[] };
export type Waveform = Range & { revision: number; channels: { channel: number; raw?: boolean; unit: string; latest?: { time: number; value: number } | null; segments: Segment[] }[]; complete: boolean; omitted_segments?: number; unknown_time?: number; invalid_records?: number };
export type Statistics = { revision: number; channels: {
  channel: number; raw?: boolean; count: number; min: number | null; max: number | null; mean: number | null;
  std: number | null; rms: number | null; span_s: number | null; segments: number; gaps: number;
  complete: boolean; unit: string;
}[] };

export type SamplingRate = { request_mhz: number; actual_mhz: number };
