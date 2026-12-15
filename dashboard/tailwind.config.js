/** @type {import('tailwindcss').Config} */
export default {
  content: ['./index.html', './src/**/*.{ts,tsx}'],
  theme: {
    extend: {
      colors: {
        base: '#0B0F14',
        night: '#0B0F14',
        panel: '#121821',
        line: '#233042',
        ink: '#E6EDF3',
        mute: '#8B9BB0',
        ok: '#22C55E',
        p: '#38BDF8',
        warn: '#F59E0B',
        crit: '#EF4444',
      },
      fontFamily: {
        sans: ['"Segoe UI"', 'system-ui', '-apple-system', 'Roboto', 'Helvetica', 'Arial', 'sans-serif'],
        mono: ['"Cascadia Mono"', '"SF Mono"', 'Consolas', 'Menlo', 'ui-monospace', 'monospace'],
      },
    },
  },
  plugins: [],
};
