package com.ysbing.audioshare;

public class Options {
    String socketName;
    String connectCode;
    boolean listen;
    boolean diagnostics;
    boolean clockSync;
    boolean wireless;
    int bufferMs;
    boolean adaptive;
    boolean oboe;
    int minBufferMs;
    int maxBufferMs;
    int targetDelayMs;
    int maxDelayMs;
    boolean autoDelay;
    boolean timedPcm;
    boolean prepareOutput;
    int initialRecoveryBaseMs;
    int initialRecoveryMs;
    int learnedRecoveryMs;

    public static Options parse(String... args) {
        Options options = new Options();

        for (String arg : args) {
            int equalIndex = arg.indexOf('=');
            if (equalIndex == -1) {
                throw new IllegalArgumentException("ARGUMENT_FORMAT_INVALID");
            }
            String key = arg.substring(0, equalIndex);
            String value = arg.substring(equalIndex + 1);
            switch (key) {
                case "socketName":
                    options.socketName = value;
                    break;
                case "connectCode":
                    options.connectCode = value;
                    break;
                case "listen":
                    options.listen = Boolean.parseBoolean(value);
                    break;
                case "diagnostics":
                    options.diagnostics = Boolean.parseBoolean(value);
                    break;
                case "clockSync":
                    options.clockSync = Boolean.parseBoolean(value);
                    break;
                case "wireless":
                    options.wireless = Boolean.parseBoolean(value);
                    break;
                case "bufferMs":
                    options.bufferMs = parseBuffer(value);
                    break;
                case "adaptive":
                    options.adaptive = Boolean.parseBoolean(value);
                    break;
                case "output":
                    options.oboe = value.equals("oboe");
                    break;
                case "minBufferMs":
                    options.minBufferMs = parseBuffer(value);
                    break;
                case "maxBufferMs":
                    options.maxBufferMs = parseBuffer(value);
                    break;
                case "targetDelayMs":
                    options.targetDelayMs = parseBuffer(value);
                    break;
                case "maxDelayMs":
                    options.maxDelayMs = parseBuffer(value);
                    break;
                case "autoDelay":
                    options.autoDelay = Boolean.parseBoolean(value);
                    break;
                case "timedPcm":
                    options.timedPcm = Boolean.parseBoolean(value);
                    break;
                case "prepareOutput":
                    options.prepareOutput = Boolean.parseBoolean(value);
                    break;
                case "initialRecoveryBaseMs":
                    options.initialRecoveryBaseMs = parseBuffer(value);
                    break;
                case "initialRecoveryMs":
                    options.initialRecoveryMs = parseBuffer(value);
                    break;
                case "learnedRecoveryMs":
                    options.learnedRecoveryMs = parseBuffer(value);
                    break;
                default:
                    break;
            }
        }

        if (options.socketName == null) throw new IllegalArgumentException("SOCKET_NAME_REQUIRED");
        if (options.connectCode == null) throw new IllegalArgumentException("CONNECT_CODE_REQUIRED");
        if ((options.minBufferMs == 0) != (options.maxBufferMs == 0)
                || options.minBufferMs > options.maxBufferMs) {
            throw new IllegalArgumentException("INVALID_ADAPTIVE_BUFFER_RANGE");
        }
        if ((!options.learnedDelay() && (options.targetDelayMs == 0 && !options.autoDelay)
                != (options.maxDelayMs == 0))
                || options.targetDelayMs > options.maxDelayMs || options.timedPcm && !options.autoDelay) {
            throw new IllegalArgumentException("INVALID_DELAY_RANGE");
        }
        if ((options.initialRecoveryBaseMs == 0) != (options.initialRecoveryMs == 0)
                || options.initialRecoveryBaseMs > options.initialRecoveryMs
                || options.initialRecoveryMs > options.maxDelayMs) {
            throw new IllegalArgumentException("INVALID_INITIAL_RECOVERY");
        }

        return options;
    }

    boolean learnedDelay() { return timedPcm && autoDelay && maxDelayMs == 0; }

    int autoRecoveryMax() { return wireless ? 150 : 100; }

    private static int parseBuffer(String value) {
        int milliseconds = Integer.parseInt(value);
        if (milliseconds < 10 || milliseconds > 1000) {
            throw new IllegalArgumentException("BUFFER_DURATION_OUT_OF_RANGE");
        }
        return milliseconds;
    }
}
