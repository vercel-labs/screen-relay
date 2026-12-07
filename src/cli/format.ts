import type { OutputOptions } from './mode.js';
import type { NextCommand } from '../protocol/errors.js';
import { theme } from './theme.js';

/** Splits a command line on whitespace while keeping single- and double-quoted runs together. */
export function tokens(command: string): string[] {
  const result: string[] = [];
  let token = '';
  let quote = '';
  for (const character of command) {
    if (quote) {
      if (character === quote) quote = '';
      else token += character;
    } else if (character === "'" || character === '"') quote = character;
    else if (/\s/.test(character)) {
      if (token) result.push(token);
      token = '';
    } else token += character;
  }
  if (token) result.push(token);
  return result;
}

export function nextCommand(command: string): NextCommand {
  return { command, argv: tokens(command) };
}

export function nextFor(command: string): NextCommand[] {
  return [nextCommand(command)];
}

export function quote(value: string): string {
  return /^[A-Za-z0-9_./:@=-]+$/.test(value) ? value : `'${value.replaceAll("'", "'\\''")}'`;
}

export function field(value: unknown): string {
  if (typeof value !== 'string') {
    return typeof value === 'number' || typeof value === 'boolean' || typeof value === 'bigint' ? String(value) : '';
  }
  return value.replace(/[\t\r\n\u0085\u2028\u2029]+/g, ' ').replace(/[\p{Cc}\p{Bidi_Control}]/gu, '');
}

export function isCount(value: unknown): value is number {
  return typeof value === 'number' && Number.isSafeInteger(value) && value >= 0;
}

export function screenResolution(caps: { width?: unknown; height?: unknown } | null): string | undefined {
  const width = caps?.width, height = caps?.height;
  return isCount(width) && width > 0 && isCount(height) && height > 0 ? `${width}x${height}` : undefined;
}

export function row(label: string, value: unknown, args: OutputOptions = {}): string {
  const gutter = theme(args).plain ? '' : ' ';
  return `${gutter}${field(label).padEnd(16)}${field(value)}`;
}

export function receipt(label: string, value: unknown, args: OutputOptions = {}): string {
  const style = theme(args);
  const name = field(label), text = field(value);
  return style.plain ? `${style.primary(name)} ${text}` : `${style.success} ${style.primary(name.padEnd(16))}${text}`;
}

export function nextStep(benefit: string, command: string, args: OutputOptions = {}): string {
  const instruction = field(command) === command ? theme(args).command(command) : 'Command omitted because it contains nonprinting characters.';
  return `\n  ${field(benefit)}:\n    ${instruction}`;
}

export function hintStep(instruction: string, hint: string): string {
  return `\n  ${field(instruction)}:\n    ${field(hint)}`;
}

export function sessionCommand(command: string, name: string): string {
  return `screen-relay ${command}${name === 'default' ? '' : ` --name ${quote(name)}`}`;
}

export function count(value: number, noun: string): string {
  return `${value} ${noun}${value === 1 ? '' : 's'}`;
}

export function duration(seconds: number): string {
  const rounded = Math.max(0, Math.round(seconds));
  return rounded < 60 ? `${rounded}s` : `${Math.floor(rounded / 60)}m${rounded % 60 ? ` ${rounded % 60}s` : ''}`;
}

export function size(bytes: number): string {
  return bytes < 1000 ? count(bytes, 'byte') : bytes < 1e6 ? `${(bytes / 1000).toFixed(1)} kB` : `${(bytes / 1e6).toFixed(1)} MB`;
}
