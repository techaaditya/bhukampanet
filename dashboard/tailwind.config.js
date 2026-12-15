/** @type {import('tailwindcss').Config} */
export default {
  content: ['./index.html', './src/**/*.{ts,tsx}'],
  theme: {
    extend: {
      colors: {
        base: '#090D11',
        night: '#090D11',
        panel: '#0E141B',
        line: '#1D2835',
        ink: '#E8E6DF',
        mute: '#8696A8',
        ok: '#22C55E',
        p: '#38BDF8',
        warn: '#F59E0B',
        crit: '#EF4444',
      },
      fontFamily: {
        display: ['"Bhk Display"', 'Bahnschrift', '"Arial Narrow"', 'sans-serif'],
        sans: ['"Segoe UI"', 'system-ui', '-apple-system', 'Roboto', 'Helvetica', 'Arial', 'sans-serif'],
        mono: ['"Cascadia Mono"', '"SF Mono"', 'Consolas', 'Menlo', 'ui-monospace', 'monospace'],
      },
    },
  },
  plugins: [],
};
