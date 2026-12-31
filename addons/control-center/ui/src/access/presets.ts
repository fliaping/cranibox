import { capabilities, type Capability, type Modes } from './types';

export type AccessPreset = 'messages' | 'ask' | 'auto' | 'trusted';
export type AccessLevel = AccessPreset | 'custom';

export type AccessPresetInfo = {
  id: AccessPreset;
  zh: string;
  en: string;
  detailZh: string;
  detailEn: string;
  useZh: string;
  useEn: string;
  securityZh: string;
  securityEn: string;
  tone: 'good' | 'accent' | 'warn';
};

/** User-facing choices. They are presets over the existing flat Modes contract. */
export const accessPresets: AccessPresetInfo[] = [
  {
    id: 'messages',
    zh: '只允许消息',
    en: 'Messages only',
    detailZh: '只允许消息和任务，终端、文件、屏幕等能力默认关闭。',
    detailEn: 'Only messages and tasks are available; terminal, files and screen access stay off by default.',
    useZh: '只想联络设备，不希望它操作本机',
    useEn: 'You only want to communicate with this device',
    securityZh: '最高',
    securityEn: 'Highest',
    tone: 'good',
  },
  {
    id: 'ask',
    zh: '每次询问',
    en: 'Ask every time',
    detailZh: '可以提出各种请求，但每次使用前都先让你确认。',
    detailEn: 'The device can request different capabilities, but asks you before each use.',
    useZh: '第一次使用，或你还不确定是否信任对方',
    useEn: 'First use, or when you are not sure you trust the device yet',
    securityZh: '高',
    securityEn: 'High',
    tone: 'good',
  },
  {
    id: 'auto',
    zh: '日常协作（推荐）',
    en: 'Daily collaboration (recommended)',
    detailZh: '常用操作直接完成；屏幕控制、危险命令和远程更新仍需确认。',
    detailEn: 'Routine work runs directly; screen control, dangerous commands and updates still ask you.',
    useZh: '日常开发、传文件、看终端，想减少重复确认',
    useEn: 'Daily development and terminal work without repeated prompts',
    securityZh: '平衡',
    securityEn: 'Balanced',
    tone: 'accent',
  },
  {
    id: 'trusted',
    zh: '完整控制',
    en: 'Full control',
    detailZh: '常用操作和屏幕控制直接可用；危险命令和更新仍会逐次确认。',
    detailEn: 'Routine work and screen control run directly; dangerous commands and updates still ask each time.',
    useZh: '这是你自己的设备，且你希望远程操作尽量顺手',
    useEn: 'This is your own device and you want remote work to feel seamless',
    securityZh: '较低',
    securityEn: 'Lower',
    tone: 'warn',
  },
];

/** Capabilities that need a separately understood opt-in. */
export const ownerOnly: Capability[] = ['update', 'llm', 'vault'];
export const independentCapabilities: Capability[] = ['llm', 'vault', 'port_forward'];
const screenControl: Capability[] = ['computer', 'update', 'llm', 'vault'];

/** The full advanced editor, including capabilities that were previously invisible here. */
export const advancedGroups: {
  id: string;
  zh: string;
  en: string;
  descriptionZh: string;
  descriptionEn: string;
  caps: Capability[];
  risk?: boolean;
  always?: boolean;
}[] = [
  { id: 'messages', zh: '消息与任务', en: 'Messages & tasks', descriptionZh: '允许对方收发消息并提交协作任务。', descriptionEn: 'Let the device exchange messages and collaboration tasks.', caps: ['messages'] },
  { id: 'terminal', zh: '终端与命令', en: 'Terminal & commands', descriptionZh: '打开终端或执行命令。', descriptionEn: 'Open terminals or run commands.', caps: ['terminals', 'exec'], risk: true },
  { id: 'projects', zh: '项目与空间', en: 'Projects & spaces', descriptionZh: '查看、同步项目和管理虚拟空间。', descriptionEn: 'View and sync projects and manage virtual spaces.', caps: ['projects', 'spaces'], risk: true },
  { id: 'desktop', zh: '远程桌面', en: 'Remote desktop', descriptionZh: '查看本机桌面。屏幕输入另有单独开关。', descriptionEn: 'View this desktop. Screen input has a separate switch.', caps: ['desktop'], risk: true },
  { id: 'computer', zh: 'Agent 控制屏幕', en: 'Agent screen control', descriptionZh: '允许 Agent 使用鼠标、键盘和窗口。', descriptionEn: 'Let an Agent use the mouse, keyboard and windows.', caps: ['computer'], risk: true },
  { id: 'browser', zh: '浏览器', en: 'Browser', descriptionZh: '允许 Agent 操作共享的浏览器标签页。', descriptionEn: 'Let an Agent operate shared browser tabs.', caps: ['browser'], risk: true },
  { id: 'activity', zh: '活动记录', en: 'Activity records', descriptionZh: '读取协作记录和任务状态。', descriptionEn: 'Read collaboration records and task status.', caps: ['activity'] },
  { id: 'model', zh: '模型与凭据', en: 'Models & credentials', descriptionZh: '使用模型或同步保存的账号凭据，建议保持「询问」。', descriptionEn: 'Use models or saved credentials; keeping Ask is recommended.', caps: ['llm', 'vault'], risk: true, always: true },
  { id: 'update', zh: '远程更新', en: 'Remote updates', descriptionZh: '检查并申请更新；安装更新仍会单独确认。', descriptionEn: 'Check and request updates; installing still asks separately.', caps: ['update'], risk: true, always: true },
  { id: 'network', zh: '端口转发', en: 'Port forwarding', descriptionZh: '访问本机回环地址上的 TCP 服务。', descriptionEn: 'Reach TCP services bound to this device’s loopback.', caps: ['port_forward'], risk: true },
];

export function levelModes(level: AccessPreset, own: boolean): Modes {
  return Object.fromEntries(capabilities.map(cap => [
    cap,
    cap === 'messages'
      ? 'allow'
      : level === 'messages' || cap === 'port_forward' || ownerOnly.includes(cap) && !own
        ? 'off'
        : level === 'ask' || level === 'auto' && screenControl.includes(cap)
          ? 'ask'
          : 'allow',
  ])) as Modes;
}

/** Independent capabilities do not change the high-level preset label. */
export function levelOf(modes: Modes, own: boolean): AccessLevel {
  return accessPresets.find(preset => capabilities.every(cap => independentCapabilities.includes(cap) || levelModes(preset.id, own)[cap] === (modes[cap] ?? 'off')))?.id || 'custom';
}

export function presetInfo(level: AccessLevel): AccessPresetInfo | null {
  return accessPresets.find(preset => preset.id === level) || null;
}

export function presetExceptions(modes: Modes, own: boolean, level: AccessPreset): Capability[] {
  const expected = levelModes(level, own);
  return capabilities.filter(cap => expected[cap] !== (modes[cap] ?? 'off'));
}
