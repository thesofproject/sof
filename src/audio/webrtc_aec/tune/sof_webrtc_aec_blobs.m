% Export configuration blobs for the WebRTC AEC
%
% This script creates the bytes control blobs of struct webrtc_aec_config
% in src/audio/webrtc_aec/webrtc_aec.h for the topology and for sof-ctl.
% Run the script interactively from Octave shell with just command:
%
% sof_webrtc_aec_blobs
%
% There are no arguments for the function. Or from SOF level directory
% with command:
%
% cd src/audio/webrtc_aec/tune; octave sof_webrtc_aec_blobs.m
%
% The blobs are
%   default - the Kconfig defaults
%   wov     - wake on voice, the Float AEC outputs the linear filter error
%             for a mono echo reference and AEC3 with the linear output,
%             fixed delay and 640 kB arena is used for a stereo reference
%   voip    - residual echo suppression enabled in the Float AEC and AEC3

% SPDX-License-Identifier: BSD-3-Clause
%
% Copyright (c) 2026, Intel Corporation.

function sof_webrtc_aec_blobs()

	sof_tools = '../../../../tools';
	sof_tplg = fullfile(sof_tools, 'topology/topology2');
	sof_tplg_aec = fullfile(sof_tplg, 'include/components/webrtc-aec');
	sof_ctl_aec = fullfile(sof_tools, 'ctl/ipc4/webrtc_aec');

	sof_webrtc_aec_paths(true);
	mkdir_if_missing(sof_tplg_aec);
	mkdir_if_missing(sof_ctl_aec);

	% Defaults, as the Kconfig defaults
	def = webrtc_aec_defaults();
	export_blob(def, 'default', sof_tplg_aec, sof_ctl_aec);

	% Wake on voice, the Float AEC keeps the near-end talker intact with the
	% linear output. AEC3 for a stereo reference as in the
	% app/webrtc_aec3_static_overlay.conf settings.
	wov = def;
	wov.aec3_delay_ms = 8;
	wov.aec3_external_delay_est = 1;
	wov.aec3_filter_blocks = 8;
	wov.aec3_coarse_filter_blocks = 4;
	wov.aec3_linear_output = 1;
	wov.aec3_adapt_rate_pct = 50;
	wov.aec3_stereo_content_detect = 0;
	wov.aec3_arena_kb = 640;
	export_blob(wov, 'wov', sof_tplg_aec, sof_ctl_aec);

	% VoIP, suppress also the residual echo
	voip = def;
	voip.float_linear_output = 0;
	voip.aec3_linear_output = 0;
	export_blob(voip, 'voip', sof_tplg_aec, sof_ctl_aec);

	sof_webrtc_aec_paths(false);
end

% The fields in the order of struct webrtc_aec_config
function cfg = webrtc_aec_defaults()
	cfg.backend = 0;		% 0 auto, 1 Float AEC, 2 AEC3, 3 AECm
	cfg.suppression = 1;		% 0 - 2
	cfg.mic_delay_ms = 8;		% 0 - 20
	cfg.downmix_ref = 0;
	cfg.float_delay_ms = 0;		% 0 - 15
	cfg.float_ref_gain = 16;	% 1 - 256
	cfg.float_linear_output = 1;
	cfg.float_mu_permille = 0;	% 0 - 1000, 0 for the library default
	cfg.float_delay_agnostic = 0;
	cfg.aec3_delay_ms = 20;		% 0 - 500
	cfg.aec3_external_delay_est = 0;
	cfg.aec3_filter_blocks = 12;	% 1 - 30
	cfg.aec3_coarse_filter = 1;
	cfg.aec3_coarse_filter_blocks = 0; % 0 - 30, 0 for the refined length
	cfg.aec3_linear_output = 0;
	cfg.aec3_adapt_rate_pct = 100;	% 10 - 100
	cfg.aec3_stereo_content_detect = 1;
	cfg.aec3_arena_kb = 0;		% 0 - 4096, 0 for the heap
	cfg.aecm_delay_ms = 20;		% 0 - 500
	cfg.aecm_filter_len_ms = 64;	% 32, 64 or 128
end

function export_blob(cfg, name, tplg_dir, ctl_dir)
	blob8 = sof_webrtc_aec_build_blob(cfg);
	tplg2_fn = sprintf('%s/%s.conf', tplg_dir, name);
	sof_tplg2_write(tplg2_fn, blob8, 'webrtc_aec_config', ...
			'Exported with script sof_webrtc_aec_blobs.m', ...
			'cd src/audio/webrtc_aec/tune; octave sof_webrtc_aec_blobs.m');
	ctl_fn = sprintf('%s/%s.txt', ctl_dir, name);
	sof_alsactl_write(ctl_fn, blob8);
end

function blob8 = sof_webrtc_aec_build_blob(cfg)
	blob_type = 0;
	blob_param_id = 1; % WEBRTC_AEC_CONFIG_PARAM_ID
	values = cell2mat(struct2cell(cfg));
	data_length = length(values);
	data_size = 4 * data_length;
	ipc_ver = 4;
	[abi_bytes, abi_size] = sof_get_abi(data_size, ipc_ver, blob_type, blob_param_id);
	blob_size = data_size + abi_size;
	blob8 = uint8(zeros(1, blob_size));
	blob8(1:abi_size) = abi_bytes;
	j = abi_size + 1;
	for i = 1:data_length
		blob8(j:j+3) = word2byte(int32(values(i)));
		j = j + 4;
	end
end

function mkdir_if_missing(d)
	if ~exist(d, 'dir')
		mkdir(d);
	end
end

function sof_webrtc_aec_paths(enable)
	common = '../../../../tools/tune/common';
	if enable
		addpath(common);
	else
		rmpath(common);
	end
end

function bytes = word2byte(word)
	sh = [0 -8 -16 -24];
	w = typecast(int32(word), 'uint32');
	bytes = uint8(zeros(1, 4));
	for i = 1:4
		bytes(i) = bitand(bitshift(w, sh(i)), 255);
	end
end
