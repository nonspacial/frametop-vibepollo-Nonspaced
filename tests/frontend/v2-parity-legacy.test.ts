import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mount, shallowMount } from '@vue/test-utils';
import { createPinia, setActivePinia } from 'pinia';
import { createI18n } from 'vue-i18n';
import { NCheckbox } from 'naive-ui';
import messagesEn from '@/public/assets/locale/en.json';
import AudioVideo from '@/configs/tabs/AudioVideo.vue';
import FrameLimiterStep from '@/configs/tabs/audiovideo/FrameLimiterStep.vue';
import ConfigFieldRenderer from '@/ConfigFieldRenderer.vue';
import PlatformLayout from '@/PlatformLayout.vue';
import { useConfigStore } from '@/stores/config';
import { http } from '@/http';

function setupConfig(config: Record<string, unknown>, platform = 'linux') {
  const pinia = createPinia();
  setActivePinia(pinia);
  const store = useConfigStore();
  store.metadata = { platform };
  store.setConfig(config);
  return { store, pinia };
}

function plugins(pinia: ReturnType<typeof createPinia>) {
  return [
    pinia,
    createI18n({ legacy: false, locale: 'en', messages: { en: messagesEn } }),
  ];
}

beforeEach(() => {
  vi.spyOn(http, 'get').mockResolvedValue({ status: 200, data: {} } as never);
});

afterEach(() => {
  vi.restoreAllMocks();
  setActivePinia(undefined);
});

function mountAudioVideo(platform: string) {
  const { store, pinia } = setupConfig({ virtual_display_mode: 'per_client' }, platform);
  const wrapper = mount(AudioVideo, {
    global: {
      plugins: plugins(pinia),
      provide: { i18n: { t: (key: string) => key } },
      stubs: {
        PlatformLayout: false,
        ConfigFieldRenderer: true,
        AdapterNameSelector: true,
        DisplayOutputSelector: true,
        DisplayDeviceOptions: true,
        DisplayModesSettings: true,
        FrameLimiterStep: true,
      },
    },
  });
  return { store, wrapper };
}

describe('legacy configuration behavior', () => {
  it('renders the Wayland HDR checkbox only for Linux and writes its real config model', async () => {
    const { store, wrapper } = mountAudioVideo('linux');
    const checkbox = wrapper.findAllComponents(NCheckbox).find((item) => item.text().includes('Wayland HDR compatibility'));
    expect(checkbox).toBeDefined();
    await checkbox.vm.$emit('update:checked', true);
    expect(store.config.wayland_hdr_compatibility).toBe(true);
    await wrapper.unmount();

    const { store: windowsStore, wrapper: windows } = mountAudioVideo('windows');
    expect(windows.findAllComponents(NCheckbox).some((item) => item.text().includes('Wayland HDR compatibility'))).toBe(false);
    expect(windowsStore.config.wayland_hdr_compatibility).toBe(false);
    await windows.unmount();
  });

  it('renders the Remote Monitor options on Windows and Linux and saves them to the config API', async () => {
    const labels: Record<string, string> = {
      remote_monitor_mute_audio: 'Mute audio on Remote Monitor',
      remote_monitor_disconnect_on_stream_end: 'Disconnect when the Remote Monitor stream ends',
      remote_monitor_disconnect_on_client_disconnect: 'Disconnect with the client',
      remote_monitor_terminate_on_first_request: 'Terminate on the first request',
    };
    const post = vi.spyOn(http, 'post').mockResolvedValue({ status: 200, data: {} } as never);
    const patch = vi.spyOn(http, 'patch').mockResolvedValue({ status: 200, data: {} } as never);

    for (const platform of ['linux', 'windows']) {
      post.mockClear();
      patch.mockClear();
      const { store, wrapper } = mountAudioVideo(platform);
      expect(wrapper.text(), `${platform}: options block`).toContain('Remote Monitor options');
      const checkboxes = wrapper.findAllComponents(NCheckbox);
      for (const [key, label] of Object.entries(labels)) {
        const checkbox = checkboxes.find((item) => item.text().includes(label));
        expect(checkbox, `${platform}: ${key} checkbox`).toBeDefined();
        expect(store.config[key], `${platform}: ${key} default`).toBe(false);
        await checkbox.vm.$emit('update:checked', true);
        expect(store.config[key], `${platform}: ${key} after ticking`).toBe(true);
      }

      expect(await store.save(), `${platform}: save result`).toBe(true);
      const sent = Object.assign(
        {},
        ...patch.mock.calls.map((call) => call[1] as Record<string, unknown>),
        ...post.mock.calls.map((call) => call[1] as Record<string, unknown>),
      );
      expect(post.mock.calls.every((call) => call[0] === '/api/config'), `${platform}: save endpoint`).toBe(true);
      for (const key of Object.keys(labels)) {
        expect(sent[key], `${platform}: ${key} in save payload`).toBe(true);
      }
      await wrapper.unmount();
    }

    const { wrapper: macos } = mountAudioVideo('macos');
    expect(macos.text(), 'macos: options block').not.toContain('Remote Monitor options');
    await macos.unmount();
  });

  it('renders Linux limiter choices and connects provider and MangoHUD method controls to config', async () => {
    const { store, pinia } = setupConfig({
      frame_limiter_enable: true,
      frame_limiter_provider: 'auto',
      mangohud_limiter_method: 'late',
      virtual_display_mode: 'per_client',
    });
    const wrapper = shallowMount(FrameLimiterStep, {
      props: { stepLabel: 'Step 4' },
      global: {
        plugins: plugins(pinia),
        stubs: {
          ConfigFieldRenderer: false,
        },
      },
    });

    const provider = wrapper.findAllComponents(ConfigFieldRenderer).find((field) =>
      field.props('settingKey') === 'frame_limiter_provider',
    );
    expect(provider).toBeDefined();
    expect(provider?.props('options').map((option: { value: string }) => option.value)).toEqual([
      'auto',
      'mangohud-proton',
      'proton',
      'mangohud',
      'none',
    ]);
    await provider?.vm.$emit('update:modelValue', 'mangohud');
    expect(store.config.frame_limiter_provider).toBe('mangohud');

    const method = wrapper.findAllComponents(ConfigFieldRenderer).find((field) =>
      field.props('settingKey') === 'mangohud_limiter_method',
    );
    expect(method).toBeDefined();
    const methodOptions = method?.props('options');
    expect(methodOptions.map((option: { value: string; label: string }) => option.value)).toEqual([
      'early',
      'late',
    ]);
    expect(methodOptions.every((option: { label: string }) => option.label.length > 0)).toBe(true);
    await method?.vm.$emit('update:modelValue', 'early');
    expect(store.config.mangohud_limiter_method).toBe('early');
    await wrapper.unmount();
  });
});
