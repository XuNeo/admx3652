// Bit order matches sdk/dvm_sdk/cli.py _CHANNEL_NAMES and wire/dvm_wire.h
// enum dvm_channel. config.c dvm_select_source selects the internal mux source;
// the low bit chooses one of the two physical analog paths, not another input.
type SourceGroup = {
  readonly name: string;
  readonly description: string;
  readonly sources: readonly { readonly bit: number; readonly name: string }[];
};

export const SOURCE_GROUPS: readonly SourceGroup[] = [
  {
    name: '物理输入',
    description: '仅 CH0、CH1 是外部物理输入。',
    sources: [{ bit: 0, name: 'CH0' }, { bit: 1, name: 'CH1' }],
  },
  {
    name: '内部源',
    description: 'AZ：自动归零（参考地）；PC：预充电；REF：参考源；DAC：DAC 源；GND：参考地（REF_GND）。后缀 0/1 对应两路模拟路径，不是额外物理输入。',
    sources: [
      { bit: 2, name: 'AZ0' }, { bit: 3, name: 'AZ1' },
      { bit: 4, name: 'PC0' }, { bit: 5, name: 'PC1' },
      { bit: 6, name: 'REF0' }, { bit: 7, name: 'REF1' },
      { bit: 8, name: 'DAC0' }, { bit: 9, name: 'DAC1' },
      { bit: 10, name: 'GND0' }, { bit: 11, name: 'GND1' },
    ],
  },
] as const;

export function sourceNames(mask: number | null | undefined): string {
  if (mask == null) return '—';
  const names = SOURCE_GROUPS.flatMap(group => group.sources)
    .filter(source => mask & (1 << source.bit)).map(source => source.name);
  return names.length ? names.join('、') : '无';
}
