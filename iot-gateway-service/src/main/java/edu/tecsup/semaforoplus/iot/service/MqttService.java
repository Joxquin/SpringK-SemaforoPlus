package edu.tecsup.semaforoplus.iot.service;

import com.fasterxml.jackson.databind.ObjectMapper;
import edu.tecsup.semaforoplus.iot.dto.Esp32CentralPayload;
import edu.tecsup.semaforoplus.iot.dto.TrafficControlPayload;
import edu.tecsup.semaforoplus.iot.model.TrafficNodeStatus;
import jakarta.annotation.PostConstruct;
import jakarta.annotation.PreDestroy;
import org.eclipse.paho.client.mqttv3.*;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.springframework.beans.factory.annotation.Value;
import org.springframework.scheduling.annotation.Scheduled;
import org.springframework.stereotype.Service;

import java.nio.charset.StandardCharsets;
import java.util.Map;

@Service
public class MqttService {
    private static final Logger log = LoggerFactory.getLogger(MqttService.class);

    @Value("${mqtt.broker-url:tcp://localhost:1883}")
    private String brokerUrl;

    @Value("${mqtt.client-id:semaforoplus-iot-gateway}")
    private String clientId;

    @Value("${mqtt.topic-prefix:semaforoplus/node-01}")
    private String topicPrefix;

    @Value("${mqtt.username:}")
    private String username;

    @Value("${mqtt.password:}")
    private String password;

    private final HardwareStateService hardwareStateService;
    private final ObjectMapper objectMapper;
    private MqttClient client;

    public MqttService(HardwareStateService hardwareStateService, ObjectMapper objectMapper) {
        this.hardwareStateService = hardwareStateService;
        this.objectMapper = objectMapper;
    }

    @PostConstruct
    public void connect() {
        try {
            client = new MqttClient(brokerUrl, clientId + "-" + System.currentTimeMillis());
            MqttConnectOptions opts = new MqttConnectOptions();
            opts.setAutomaticReconnect(true);
            opts.setCleanSession(true);
            opts.setConnectionTimeout(5);
            if (username != null && !username.isBlank()) {
                opts.setUserName(username);
                opts.setPassword(password.toCharArray());
            }

            client.setCallback(new MqttCallbackExtended() {
                @Override
                public void connectComplete(boolean reconnect, String serverURI) {
                    subscribeTopics();
                }

                @Override
                public void connectionLost(Throwable cause) {
                    log.warn("MQTT connection lost: {}", cause != null ? cause.getMessage() : "unknown");
                }

                @Override
                public void messageArrived(String topic, MqttMessage message) {
                    handleIncoming(topic, new String(message.getPayload(), StandardCharsets.UTF_8));
                }

                @Override
                public void deliveryComplete(IMqttDeliveryToken token) {}
            });

            client.connect(opts);
            subscribeTopics();
            log.info("Connected to MQTT broker at {}", brokerUrl);
        } catch (Exception e) {
            log.warn("MQTT broker unavailable at {}: {}", brokerUrl, e.getMessage());
        }
    }

    @PreDestroy
    public void disconnect() {
        try {
            if (client != null && client.isConnected()) {
                client.disconnect();
                client.close();
            }
        } catch (Exception ignored) {}
    }

    private void subscribeTopics() {
        try {
            if (client != null && client.isConnected()) {
                client.subscribe(topicPrefix + "/central/telemetry", 0);
                client.subscribe(topicPrefix + "/central/status", 1);
                client.subscribe("semaforoplus/+/logs", 0);
            }
        } catch (Exception e) {
            log.warn("Failed to subscribe MQTT topics: {}", e.getMessage());
        }
    }

    private void handleIncoming(String topic, String payload) {
        try {
            if (topic.endsWith("/logs")) {
                log.info("[ESP32-LOG][{}] {}", topic, payload);
            } else if (topic.endsWith("/central/telemetry")) {
                Esp32CentralPayload dto = objectMapper.readValue(payload, Esp32CentralPayload.class);
                hardwareStateService.updateEsp32Telemetry(dto);
            } else if (topic.endsWith("/central/status")) {
                hardwareStateService.markEsp32Status(payload.trim());
            }
        } catch (Exception e) {
            log.debug("Failed to process MQTT message on {}: {}", topic, e.getMessage());
        }
    }

    public void publishTrafficCommand(TrafficControlPayload payload) {
        try {
            if (client != null && client.isConnected()) {
                int priorityLane = "CAM-02".equals(payload.emergencyCamId()) ? 2 : 1;
                Map<String, Object> cmd = new java.util.LinkedHashMap<>();
                cmd.put("phase", payload.phase());
                cmd.put("mode", payload.mode() != null ? payload.mode() : "ADAPTATIVO");
                cmd.put("sem1State", payload.sem1State());
                cmd.put("sem2State", payload.sem2State());
                cmd.put("sem1Remaining", payload.sem1Remaining());
                cmd.put("sem2Remaining", payload.sem2Remaining());
                cmd.put("sem1AllocatedSeconds", payload.sem1GreenAllocated());
                cmd.put("sem2AllocatedSeconds", payload.sem2GreenAllocated());
                cmd.put("yellowSeconds", payload.yellowSeconds() != null ? payload.yellowSeconds() : 3);
                cmd.put("allRedSeconds", payload.allRedSeconds() != null ? payload.allRedSeconds() : 2);
                cmd.put("emergencyActive", payload.emergencyActive());
                cmd.put("priorityLane", priorityLane);
                String json = objectMapper.writeValueAsString(cmd);
                MqttMessage msg = new MqttMessage(json.getBytes(StandardCharsets.UTF_8));
                msg.setQos(1);
                msg.setRetained(false);
                client.publish(topicPrefix + "/central/command", msg);
            }
        } catch (Exception e) {
            log.debug("Failed to publish MQTT command: {}", e.getMessage());
        }
    }

    @Scheduled(fixedRate = 1000)
    public void publishDisplayState() {
        try {
            if (client == null || !client.isConnected()) {
                return;
            }
            TrafficNodeStatus node = hardwareStateService.getNodeStatus();
            var sem1 = node.trafficLights().get(0);
            var sem2 = node.trafficLights().get(1);
            var cam1 = node.cameras().get(0);
            var cam2 = node.cameras().get(1);

            int rem = "GREEN".equals(sem1.currentState().name()) || "YELLOW".equals(sem1.currentState().name())
                    ? sem1.remainingSeconds()
                    : sem2.remainingSeconds();

            Map<String, Object> displayPayload = new java.util.LinkedHashMap<>();
            displayPayload.put("lane1State", sem1.currentState().name());
            displayPayload.put("lane2State", sem2.currentState().name());
            displayPayload.put("remainingSeconds", rem);
            displayPayload.put("sem1State", sem1.currentState().name());
            displayPayload.put("sem2State", sem2.currentState().name());
            displayPayload.put("sem1Remaining", sem1.remainingSeconds());
            displayPayload.put("sem2Remaining", sem2.remainingSeconds());
            displayPayload.put("emergency", node.activeEmergencyPriority());
            displayPayload.put("cam1Total", cam1.classification().totalVehicles());
            displayPayload.put("cam1Autos", cam1.classification().autos());
            displayPayload.put("cam1Combis", cam1.classification().combis());
            displayPayload.put("cam1Emergency", cam1.classification().unidadesEmergencia());
            displayPayload.put("cam2Total", cam2.classification().totalVehicles());
            displayPayload.put("cam2Autos", cam2.classification().autos());
            displayPayload.put("cam2Combis", cam2.classification().combis());
            displayPayload.put("cam2Emergency", cam2.classification().unidadesEmergencia());

            String json = objectMapper.writeValueAsString(displayPayload);
            MqttMessage msg = new MqttMessage(json.getBytes(StandardCharsets.UTF_8));
            msg.setQos(0);
            msg.setRetained(true);
            client.publish(topicPrefix + "/display/state", msg);
        } catch (Exception ignored) {}
    }
}
