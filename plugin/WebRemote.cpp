/*
 * If not stated otherwise in this file or this component's LICENSE file the
 * following copyright and licenses apply:
 *
 * Copyright 2026 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "WebRemote.h"

#include <interfaces/ITools.h>
#include <interfaces/IVoiceControl.h>

#include <cmath>
#include <cstdlib>
#include <vector>

#define API_VERSION_NUMBER_MAJOR 1
#define API_VERSION_NUMBER_MINOR 0
#define API_VERSION_NUMBER_PATCH 0

namespace WPEFramework {

namespace {

    static Plugin::Metadata<Plugin::WebRemote> metadata(
        // Version (Major, Minor, Patch)
        API_VERSION_NUMBER_MAJOR, API_VERSION_NUMBER_MINOR, API_VERSION_NUMBER_PATCH,
        // Preconditions
        {},
        // Terminations
        {},
        // Controls
        {});

    const char LINCHPIN_CALLSIGN[] = "org.rdk.LinchpinClientProxy";
    const char AUTHSERVICE_CALLSIGN[] = "org.rdk.AuthService";
    const char VOICECONTROL_CALLSIGN[] = "org.rdk.VoiceControl";
    const char KEY_TARGET_CALLSIGN[] = "org.rdk.Tools";

    const char LINCHPIN_CLIENT_ID[] = "WebRemote";
    const char METHOD_GENERATE_KEY[] = "generateKey";
    const char DATA_TYPE_KEY_PRESS[] = "keypress";
    const char DATA_TYPE_TEXT[] = "text";
    const char VOICE_NAME[] = "webremote";

    // Tools takes whole seconds, so fractional values are rounded.
    uint32_t ToSeconds(const double value)
    {
        return (value > 0) ? static_cast<uint32_t>(std::lround(value)) : 0;
    }

} // namespace

namespace Plugin {

    WebRemote::WebRemote()
        : _service(nullptr)
        , _linchpin(nullptr)
        , _topic()
        , _adminLock()
        , _notification(this)
    {
        SYSLOG(Logging::Startup, (_T("WebRemote Constructor")));
    }

    WebRemote::~WebRemote()
    {
        SYSLOG(Logging::Shutdown, (string(_T("WebRemote Destructor"))));
    }

    const string WebRemote::Initialize(PluginHost::IShell* service)
    {
        ASSERT(service != nullptr);
        ASSERT(_service == nullptr);
        ASSERT(_linchpin == nullptr);

        _adminLock.Lock();
        _service = service;
        _service->AddRef();
        _adminLock.Unlock();

        service->Register(&_notification);

        // Linchpin and AuthService may already be running; otherwise OnPluginActivated() subscribes later.
        dispatchEvent(EV_LINCHPIN_ACTIVATED);

        return string();
    }

    void WebRemote::Deinitialize(PluginHost::IShell* service)
    {
        _adminLock.Lock();
        PluginHost::IShell* shell = _service;
        _service = nullptr;
        _adminLock.Unlock();

        // Initialize() failed before taking the service, so there is nothing to undo.
        if (shell != nullptr) {
            service->Unregister(&_notification);

            // _topic stays valid until the unsubscribe below has used it.
            UnsubscribeFromLinchpin();

            shell->Release();
        }

        _adminLock.Lock();
        _topic.clear();
        _adminLock.Unlock();

        SYSLOG(Logging::Shutdown, (string(_T("WebRemote de-initialised"))));
    }

    string WebRemote::Information() const
    {
        return string();
    }

    void WebRemote::OnPluginActivated(const string& callsign)
    {
        if ((callsign == LINCHPIN_CALLSIGN) || (callsign == AUTHSERVICE_CALLSIGN)) {
            dispatchEvent(EV_LINCHPIN_ACTIVATED);
        }
    }

    void WebRemote::OnPluginDeactivated(const string& callsign)
    {
        if (callsign == LINCHPIN_CALLSIGN) {
            dispatchEvent(EV_LINCHPIN_DEACTIVATED);
        }
    }

    void WebRemote::OnMessageReceived(const string& topic, const string& payloadType, const string& payload)
    {
	LOGINFO("OnMessageReceived topic %s ", topic.c_str());
        ParamsType params;
        params.topic = topic;
        params.payloadType = payloadType;
        params.payload = payload;
        dispatchEvent(EV_MESSAGE_RECEIVED, params);
    }

    void WebRemote::dispatchEvent(Event event, const ParamsType& params)
    {
        Core::IWorkerPool::Instance().Submit(DispatchJob::Create(this, event, params));
    }

    void WebRemote::Dispatch(Event event, const ParamsType& params)
    {
        switch (event) {
        case EV_LINCHPIN_ACTIVATED:
            SubscribeToLinchpin();
            break;
        case EV_LINCHPIN_DEACTIVATED:
            UnsubscribeFromLinchpin();
            break;
        case EV_MESSAGE_RECEIVED:
            HandleMessage(params.topic, params.payloadType, params.payload);
            break;
        }
    }

    void WebRemote::SubscribeToLinchpin()
    {
        _adminLock.Lock();

        // A queued job can run after Deinitialize().
        if (_service == nullptr) {
            _adminLock.Unlock();
            return;
        }

        string topic;
        if (ResolveTopic(topic) == false) {
            _adminLock.Unlock();
            return;
        }
        _topic = topic;

        if (_linchpin == nullptr) {
            _linchpin = _service->QueryInterfaceByCallsign<Exchange::ILinchpinClientProxy>(LINCHPIN_CALLSIGN);
        }

        if (_linchpin != nullptr) {
            if (_linchpin->Register(&_notification) != Core::ERROR_NONE) {
                LOGERR("Failed to register for Linchpin notifications");
                _linchpin->Release();
                _linchpin = nullptr;
            } else {
                LOGINFO("Registered for Linchpin notifications");

                if (_linchpin->Subscribe(LINCHPIN_CLIENT_ID, _topic) == Core::ERROR_NONE) {
                    LOGINFO("Subscribe to topic %s succeeded", _topic.c_str());

                    // Delivers a message already pending on the topic, if any.
                    if (_linchpin->RegistrationCallbackOnMessageReceived(LINCHPIN_CLIENT_ID) == Core::ERROR_NONE) {
                        LOGINFO("RegistrationCallbackOnMessageReceived succeeded for %s", LINCHPIN_CLIENT_ID);
                    } else {
                        LOGERR("RegistrationCallbackOnMessageReceived failed for %s", LINCHPIN_CLIENT_ID);
                    }
                } else {
                    LOGERR("Failed to subscribe to topic %s", _topic.c_str());
                    if (_linchpin->Unregister(&_notification) != Core::ERROR_NONE) {
                        LOGERR("Failed to unregister from Linchpin notifications");
                    }
                    _linchpin->Release();
                    _linchpin = nullptr;
                }
            }
        } else {
            LOGWARN("%s is not available, waiting for activation", LINCHPIN_CALLSIGN);
        }

        _adminLock.Unlock();
    }

    void WebRemote::UnsubscribeFromLinchpin()
    {
        _adminLock.Lock();

        if (_linchpin != nullptr) {
            if (_linchpin->Unsubscribe(LINCHPIN_CLIENT_ID, _topic) == Core::ERROR_NONE) {
                LOGINFO("Unsubscribe from topic %s succeeded", _topic.c_str());
            } else {
                LOGERR("Failed to unsubscribe from topic %s", _topic.c_str());
            }
            if (_linchpin->Unregister(&_notification) == Core::ERROR_NONE) {
                LOGINFO("Unregistered from Linchpin notifications");
            } else {
                LOGERR("Failed to unregister from Linchpin notifications");
            }
            _linchpin->Release();
            _linchpin = nullptr;
        }

        _adminLock.Unlock();
    }

    // Caller holds _adminLock and _service is valid. AuthService is acquired for this call only.
    bool WebRemote::ResolveTopic(string& topic)
    {
        bool resolved = false;
        Exchange::IAuthService* authService = _service->QueryInterfaceByCallsign<Exchange::IAuthService>(AUTHSERVICE_CALLSIGN);

        if (authService == nullptr) {
            LOGWARN("%s is not available, waiting for activation", AUTHSERVICE_CALLSIGN);
        } else {
            Exchange::IAuthService::GetDeviceIdResult deviceId;
            Exchange::IAuthService::GetXDeviceIdResult xDeviceId;

            if ((authService->GetDeviceId(deviceId) != Core::ERROR_NONE) || (deviceId.success == false) || deviceId.partnerId.empty()) {
                LOGWARN("partnerId not yet available from AuthService");
            } else if ((authService->GetXDeviceId(xDeviceId) != Core::ERROR_NONE) || (xDeviceId.success == false) || xDeviceId.xDeviceId.empty()) {
                LOGWARN("xDeviceId not yet available from AuthService");
            } else {
                topic = "p:" + deviceId.partnerId + ":d:" + xDeviceId.xDeviceId + ":t:WebRemote";
                LOGINFO("Resolved topic %s", topic.c_str());
                resolved = true;
            }

            authService->Release();
        }

        return resolved;
    }

    PluginHost::IShell* WebRemote::AcquireService()
    {
        _adminLock.Lock();
        PluginHost::IShell* shell = _service;
        if (shell != nullptr) {
            shell->AddRef();
        }
        _adminLock.Unlock();

        return shell;
    }

    void WebRemote::HandleMessage(const string& topic, const string& payloadType, const string& payload)
    {
        _adminLock.Lock();
        const string subscribed = _topic;
        _adminLock.Unlock();

        LOGINFO("Message on topic %s (subscribed %s), payloadType %s", topic.c_str(), subscribed.c_str(), payloadType.c_str());

        if (topic != subscribed) {
            return;
        }

        Core::JSON::VariantContainer message;
        if (message.FromString(payload) == false) {
            LOGWARN("Payload is not a JSON object");
            return;
        }

        if (message["method"].String() != METHOD_GENERATE_KEY) {
            LOGWARN("Unsupported method %s", message["method"].String().c_str());
            return;
        }

        const Core::JSON::VariantContainer envelope = message["data"].Object();
        const string dataType = envelope["type"].String();
        const Core::JSON::VariantContainer data = envelope["value"].Object();

        if (dataType == DATA_TYPE_KEY_PRESS) {
            const string code = data["code"].String();
            char* end = nullptr;
            const long keyCode = std::strtol(code.c_str(), &end, 0);

            if ((code.empty() == false) && (*end == '\0') && (keyCode >= 0)) {
                SendKey(static_cast<int>(keyCode), static_cast<uint32_t>(data["modifier"].Number()),
                    ToSeconds(data["delay"].Double()), ToSeconds(data["duration"].Double()));
            } else if (code.empty() == false) {
                // A non numeric code is a custom key (e.g. "dog videos"), handled as a voice command.
                SendText(code);
            } else {
                LOGWARN("Key press without a code");
            }
        } else if (dataType == DATA_TYPE_TEXT) {
            const string text = data["text"].String();

            if (text.empty() == false) {
                SendText(text);
            } else {
                LOGWARN("Text message without text");
            }
        } else {
            LOGWARN("Unsupported dataType %s", dataType.c_str());
        }
    }

    bool WebRemote::SendKey(int code, uint32_t modifier, uint32_t delay, uint32_t duration)
    {
        bool success = false;
        PluginHost::IShell* shell = AcquireService();
        Exchange::ITools* tools = (shell != nullptr) ? shell->QueryInterfaceByCallsign<Exchange::ITools>(KEY_TARGET_CALLSIGN) : nullptr;

        if (tools != nullptr) {
            Exchange::ToolsKey key;
            key.code = code;
            key.modifier = static_cast<Exchange::Modifier>(modifier);
            key.delay = delay;
            key.duration = duration;

            bool generated = false;
            success = (tools->GenerateKeys(std::vector<Exchange::ToolsKey>(1, key), generated) == Core::ERROR_NONE) && generated;
            tools->Release();
        }

        if (shell != nullptr) {
            shell->Release();
        }

        if (success == false) {
            LOGERR("Failed to generate key %d", code);
        } else {
            LOGINFO("GenerateKeys succeeded: code %d, modifier %u, delay %u, duration %u", code, modifier, delay, duration);
        }
        return success;
    }

    bool WebRemote::SendText(const string& text)
    {
        bool success = false;
        Core::OptionalType<string> sessionId;
        PluginHost::IShell* shell = AcquireService();
        Exchange::IVoiceControl* voice = (shell != nullptr) ? shell->QueryInterfaceByCallsign<Exchange::IVoiceControl>(VOICECONTROL_CALLSIGN) : nullptr;

        if (voice != nullptr) {
            bool accepted = false;

            const Core::hresult result = voice->VoiceSessionRequest(Exchange::VoiceSessionRequestType::MIC_TRANSCRIPTION,
                Core::OptionalType<string>(text), Core::OptionalType<string>(), Core::OptionalType<string>(),
                Core::OptionalType<string>(string(VOICE_NAME)), Core::OptionalType<string>(), Core::OptionalType<uint32_t>(),
                accepted, sessionId);

            success = ((result == Core::ERROR_NONE) && accepted);
            voice->Release();
        }

        if (shell != nullptr) {
            shell->Release();
        }

        if (success == false) {
            LOGERR("Failed to send voice text");
        } else {
            LOGINFO("VoiceSessionRequest succeeded: sessionId %s", sessionId.IsSet() ? sessionId.Value().c_str() : "<not set>");
        }
        return success;
    }

} // namespace Plugin
} // namespace WPEFramework
