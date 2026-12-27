import { forwardRef, type ReactNode } from 'react';
import { Laptop, Monitor, Server, Smartphone, type LucideIcon, type LucideProps } from 'lucide-react';
import type { Device } from '../personal/api';
import { useOptionalApp } from './store';

type DeviceDescription = Pick<Device, 'kind' | 'name' | 'os' | 'os_version' | 'model'>;

// Inline vector marks also work inside the topology's SVG and inherit selection colors.
function mark(system: string, paths: ReactNode): LucideIcon {
  const Icon = forwardRef<SVGSVGElement, LucideProps>(({ size = 22, absoluteStrokeWidth: _, ...props }, ref) => (
    <svg ref={ref} viewBox="0 0 24 24" width={size} height={size} fill="currentColor" stroke="none"
      data-device-os={system} focusable="false" {...props}>{paths}</svg>
  ));
  Icon.displayName = system;
  return Icon;
}

const Windows = mark('windows', <path d="M2 2h9.2v9.2H2zm10.8 0H22v9.2h-9.2zM2 12.8h9.2V22H2zm10.8 0H22V22h-9.2z"/>);
const Apple = mark('macos', <path d="M16.9 1.2c.2 2.6-2 5.2-4.7 5.1-.2-2.3 1.9-4.9 4.7-5.1ZM20 8.8a5.2 5.2 0 0 0 .9 9c-.5 1.3-1.2 2.5-2 3.5-1.1 1.5-2 2-3.7 1.4-2.2-.9-3.2-.9-5.2 0-1.6.6-2.7.1-3.9-1.4C2.9 17.2 1.8 11.8 4.3 8.7c1.5-1.9 3.8-2.5 6-1.7 2 .8 2.1.8 4.2 0 1.8-.7 4.1-.2 5.5 1.8Z"/>);
const Linux = mark('linux', <path fillRule="evenodd" d="M12 1.1c-3.3 0-4.7 2.2-4.7 5.4 0 2.3-.5 3.5-2.2 6.1-1.4 2.1-2 4-1.7 5.7-1.2.7-1.6 2.2-.2 2.8l4.6 1.5c1.2.3 2-.1 2.5-1a10 10 0 0 0 3.5 0c.6.9 1.3 1.3 2.5 1l4.6-1.5c1.4-.6 1-2.1-.2-2.8.3-1.7-.3-3.6-1.7-5.7-1.7-2.6-2.2-3.8-2.2-6.1C16.8 3.3 15.3 1.1 12 1.1ZM8.6 6.9a1.4 1.9 0 1 0 2.8 0 1.4 1.9 0 1 0-2.8 0Zm4 0a1.4 1.9 0 1 0 2.8 0 1.4 1.9 0 1 0-2.8 0ZM9.4 10l2.6-1.3 2.6 1.3-2.6 1.6Zm-.5 1.7 3.1 1.7 3.1-1.7c1.7 2.6 2.6 5 1.6 6.5-.9-.3-2.2.2-2.9 1.6-1.1.3-2.5.3-3.6 0-.7-1.4-2-1.9-2.9-1.6-1-1.5-.1-3.9 1.6-6.5Z"/>);
const Android = mark('android', <path fillRule="evenodd" d="M6.4 8.3 4.3 4.7l1.2-.7 2.1 3.6a12.7 12.7 0 0 1 8.8 0L18.5 4l1.2.7-2.1 3.6A11 11 0 0 1 23 18H1a11 11 0 0 1 5.4-9.7ZM6 13.4a1.2 1.2 0 1 0 2.4 0 1.2 1.2 0 1 0-2.4 0Zm9.6 0a1.2 1.2 0 1 0 2.4 0 1.2 1.2 0 1 0-2.4 0Z"/>);

export function deviceIcon({ os, os_version, model, kind, name }: DeviceDescription): LucideIcon {
  for (const value of [os, os_version]) {
    if (!value) continue;
    if (/\b(?:macos|mac os(?: x)?|darwin|osx|ios|ipados)\b/i.test(value)) return Apple;
    if (/\b(?:windows|win32|win64)\b/i.test(value)) return Windows;
    if (/\bandroid\b/i.test(value)) return Android;
    if (/\b(?:linux|ubuntu|debian|alpine|fedora|rhel|centos|opensuse|arch|manjaro|nixos|rocky|kali|fnos|raspbian)\b/i.test(value)) return Linux;
  }
  if (/^(?:Mac|iMac|iPhone|iPad)/i.test(model ?? '')) return Apple;
  // Legacy records may have just a model or a default hostname until the next probe.
  if (!os && /^win(?:dows)?[-_.]/i.test(name)) return Windows;
  if (!os && /^(?:MacBook|Mac mini|iMac|Mac Pro|Mac Studio)/i.test(name)) return Apple;
  if (/phone|mobile/i.test(kind)) return Smartphone;
  if (/book|laptop|notebook/i.test(name + ' ' + kind)) return Laptop;
  if (/server|nas|fnos/i.test(kind + ' ' + name)) return Server;
  return Monitor;
}

export function DeviceIcon({ device, size = 22 }: { device?: DeviceDescription; size?: number }) {
  const Icon = device ? deviceIcon(device) : Monitor;
  return <Icon size={size} aria-hidden="true" />;
}

export function NodeIcon({ node, size }: { node?: string | null; size: number }) {
  const app = useOptionalApp();
  const id = node?.replace(/^(?:direct|local):/, '');
  const device = id ? app?.devices.find(d => d.node_id === id) : app?.thisDevice;
  return <DeviceIcon device={device} size={size} />;
}
