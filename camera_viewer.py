"""
ESP32-S3 Camera Viewer - PyQt5 GUI
Displays live camera stream with snapshot capability
"""

import sys
import cv2
import os
from datetime import datetime
from PyQt5.QtWidgets import (QApplication, QMainWindow, QWidget, QVBoxLayout, 
                             QHBoxLayout, QPushButton, QLabel, QLineEdit, 
                             QMessageBox, QStatusBar)
from PyQt5.QtCore import QThread, pyqtSignal, Qt, QTimer
from PyQt5.QtGui import QImage, QPixmap, QFont


class CameraThread(QThread):
    """Thread for capturing camera frames"""
    frame_ready = pyqtSignal(object)  # Emits numpy array (frame)
    connection_status = pyqtSignal(bool, str)  # (connected, message)
    
    def __init__(self, stream_url):
        super().__init__()
        self.stream_url = stream_url
        self.running = False
        self.cap = None
    
    def run(self):
        """Main thread loop"""
        self.running = True
        
        # Connect to stream
        self.cap = cv2.VideoCapture(self.stream_url)
        
        if not self.cap.isOpened():
            self.connection_status.emit(False, "Failed to connect to camera")
            return
        
        self.connection_status.emit(True, "Connected to camera")
        
        # Read frames
        while self.running:
            ret, frame = self.cap.read()
            
            if not ret:
                self.connection_status.emit(False, "Stream interrupted")
                break
            
            # Emit frame
            self.frame_ready.emit(frame)
        
        # Cleanup
        if self.cap:
            self.cap.release()
    
    def stop(self):
        """Stop the thread"""
        self.running = False
        self.wait()


class CameraViewer(QMainWindow):
    """Main application window"""
    
    def __init__(self):
        super().__init__()
        
        # Default settings
        self.esp32_ip = "192.168.1.173"
        self.stream_url = f"http://{self.esp32_ip}/stream"
        self.save_folder = "img"
        
        # Camera thread
        self.camera_thread = None
        self.current_frame = None
        
        # FPS tracking
        self.frame_count = 0
        self.fps = 0.0
        self.fps_timer = QTimer()
        
        # Video recording
        self.is_recording = False
        self.video_writer = None
        self.recording_start_time = None
        self.fps_timer.timeout.connect(self.update_fps)
        
        # Setup UI
        self.init_ui()
        
        # Create save folder
        os.makedirs(self.save_folder, exist_ok=True)
    
    def init_ui(self):
        """Initialize user interface"""
        self.setWindowTitle("ESP32-S3 Camera Viewer")
        self.setGeometry(100, 100, 900, 700)
        
        # Central widget
        central_widget = QWidget()
        self.setCentralWidget(central_widget)
        
        # Main layout
        main_layout = QVBoxLayout()
        central_widget.setLayout(main_layout)
        
        # === TOP CONTROLS ===
        controls_layout = QHBoxLayout()
        
        # IP input
        ip_label = QLabel("ESP32 IP:")
        ip_label.setFont(QFont("Arial", 10, QFont.Bold))
        controls_layout.addWidget(ip_label)
        
        self.ip_input = QLineEdit(self.esp32_ip)
        self.ip_input.setMaximumWidth(150)
        controls_layout.addWidget(self.ip_input)
        
        # Connect button
        self.connect_btn = QPushButton("Connect")
        self.connect_btn.setStyleSheet("background-color: #4CAF50; color: white; font-weight: bold; padding: 8px;")
        self.connect_btn.clicked.connect(self.toggle_connection)
        controls_layout.addWidget(self.connect_btn)
        
        # Spacer
        controls_layout.addStretch()
        
        # Capture button
        self.capture_btn = QPushButton("📸 Capture")
        self.capture_btn.setStyleSheet("background-color: #2196F3; color: white; font-weight: bold; padding: 8px; font-size: 14px;")
        self.capture_btn.setEnabled(False)
        self.capture_btn.clicked.connect(self.capture_image)
        controls_layout.addWidget(self.capture_btn)
        
        # Start Recording button
        self.start_record_btn = QPushButton("🔴 Start Recording")
        self.start_record_btn.setStyleSheet("background-color: #f44336; color: white; font-weight: bold; padding: 8px; font-size: 14px;")
        self.start_record_btn.setEnabled(False)
        self.start_record_btn.clicked.connect(self.start_recording)
        controls_layout.addWidget(self.start_record_btn)
        
        # Stop Recording button
        self.stop_record_btn = QPushButton("⏹️ Stop Recording")
        self.stop_record_btn.setStyleSheet("background-color: #757575; color: white; font-weight: bold; padding: 8px; font-size: 14px;")
        self.stop_record_btn.setEnabled(False)
        self.stop_record_btn.clicked.connect(self.stop_recording)
        controls_layout.addWidget(self.stop_record_btn)
        
        main_layout.addLayout(controls_layout)
        
        # === VIDEO DISPLAY ===
        self.video_label = QLabel()
        self.video_label.setAlignment(Qt.AlignCenter)
        self.video_label.setStyleSheet("background-color: black; border: 2px solid #333;")
        self.video_label.setMinimumSize(640, 480)
        self.video_label.setText("Click 'Connect' to start stream")
        self.video_label.setStyleSheet("background-color: #2b2b2b; color: white; font-size: 16px; border: 2px solid #333;")
        main_layout.addWidget(self.video_label)
        
        # === BOTTOM INFO ===
        info_layout = QHBoxLayout()
        
        self.fps_label = QLabel("FPS: 0.0")
        self.fps_label.setFont(QFont("Arial", 10))
        info_layout.addWidget(self.fps_label)
        
        self.resolution_label = QLabel("Resolution: N/A")
        self.resolution_label.setFont(QFont("Arial", 10))
        info_layout.addWidget(self.resolution_label)
        
        self.frame_count_label = QLabel("Frames: 0")
        self.frame_count_label.setFont(QFont("Arial", 10))
        info_layout.addWidget(self.frame_count_label)
        
        info_layout.addStretch()
        
        main_layout.addLayout(info_layout)
        
        # === STATUS BAR ===
        self.status_bar = QStatusBar()
        self.setStatusBar(self.status_bar)
        self.status_bar.showMessage("Ready")
    
    def toggle_connection(self):
        """Connect or disconnect from camera"""
        if self.camera_thread and self.camera_thread.isRunning():
            # Disconnect
            self.disconnect_camera()
        else:
            # Connect
            self.connect_camera()
    
    def connect_camera(self):
        """Start camera stream"""
        # Get IP from input
        self.esp32_ip = self.ip_input.text().strip()
        self.stream_url = f"http://{self.esp32_ip}/stream"
        
        # Update UI
        self.connect_btn.setEnabled(False)
        self.status_bar.showMessage(f"Connecting to {self.stream_url}...")
        
        # Reset counters
        self.frame_count = 0
        self.video_label.setProperty("total_frames", 0)
        
        # Start camera thread
        self.camera_thread = CameraThread(self.stream_url)
        self.camera_thread.frame_ready.connect(self.update_frame)
        self.camera_thread.connection_status.connect(self.on_connection_status)
        self.camera_thread.start()
        
        # Start FPS timer
        self.fps_timer.start(1000)  # Update every second
    
    def disconnect_camera(self):
        """Stop camera stream"""
        if self.camera_thread:
            self.camera_thread.stop()
            self.camera_thread = None
        
        self.fps_timer.stop()
        
        # Update UI
        self.connect_btn.setText("Connect")
        self.connect_btn.setStyleSheet("background-color: #4CAF50; color: white; font-weight: bold; padding: 8px;")
        self.connect_btn.setEnabled(True)
        self.capture_btn.setEnabled(False)
        self.start_record_btn.setEnabled(False)
        self.stop_record_btn.setEnabled(False)
        
        # Stop recording if active
        if self.is_recording:
            self.stop_recording()
        
        self.video_label.setText("Disconnected")
        self.status_bar.showMessage("Disconnected")
    
    def on_connection_status(self, connected, message):
        """Handle connection status updates"""
        if connected:
            self.connect_btn.setText("Disconnect")
            self.connect_btn.setStyleSheet("background-color: #4CAF50; color: white; font-weight: bold; padding: 8px;")
            self.connect_btn.setEnabled(True)
            self.capture_btn.setEnabled(True)
            self.start_record_btn.setEnabled(True)
            self.status_bar.showMessage(message)
        else:
            QMessageBox.warning(self, "Connection Error", message)
            self.disconnect_camera()
    
    def update_frame(self, frame):
        """Update video display with new frame"""
        self.current_frame = frame
        self.frame_count += 1
        
        # Track total frames
        total_frames = int(self.video_label.property("total_frames") or 0) + 1
        self.video_label.setProperty("total_frames", total_frames)
        
        # Write to video if recording
        if self.is_recording and self.video_writer:
            self.video_writer.write(frame)
        
        # Get frame info
        height, width, channels = frame.shape
        self.resolution_label.setText(f"Resolution: {width}x{height}")
        
        # Convert to QImage
        bytes_per_line = channels * width
        q_image = QImage(frame.data, width, height, bytes_per_line, QImage.Format_RGB888).rgbSwapped()
        
        # Scale to fit label while maintaining aspect ratio
        pixmap = QPixmap.fromImage(q_image)
        scaled_pixmap = pixmap.scaled(self.video_label.size(), Qt.KeepAspectRatio, Qt.SmoothTransformation)
        
        # Display
        self.video_label.setPixmap(scaled_pixmap)
    
    def update_fps(self):
        """Update FPS display"""
        self.fps = self.frame_count
        self.fps_label.setText(f"FPS: {self.fps:.1f}")
        
        # Calculate total frames received
        if self.camera_thread and self.camera_thread.isRunning():
            total_frames = int(self.video_label.property("total_frames") or 0)
            self.frame_count_label.setText(f"Frames: {total_frames}")
        
        self.frame_count = 0
    
    def capture_image(self):
        """Save current frame to file"""
        if self.current_frame is None:
            QMessageBox.warning(self, "Capture Error", "No frame available")
            return
        
        # Generate filename with timestamp
        timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        filename = f"capture_{timestamp}.jpg"
        filepath = os.path.join(self.save_folder, filename)
        
        # Save image
        success = cv2.imwrite(filepath, self.current_frame)
        
        if success:
            self.status_bar.showMessage(f"Saved: {filepath}", 2000)
        else:
            QMessageBox.critical(self, "Capture Error", "Failed to save image")
    
    def start_recording(self):
        """Start video recording"""
        if self.current_frame is None:
            QMessageBox.warning(self, "Recording Error", "No frame available")
            return
        
        # Generate filename with timestamp
        timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        filename = f"video_{timestamp}.avi"
        filepath = os.path.join(self.save_folder, filename)
        
        # Get frame dimensions
        height, width, _ = self.current_frame.shape
        
        # Create VideoWriter (using XVID codec)
        fourcc = cv2.VideoWriter_fourcc(*'XVID')
        self.video_writer = cv2.VideoWriter(filepath, fourcc, 20.0, (width, height))
        
        if not self.video_writer.isOpened():
            QMessageBox.critical(self, "Recording Error", "Failed to create video file")
            return
        
        # Update state
        self.is_recording = True
        self.recording_start_time = datetime.now()
        
        # Update UI
        self.start_record_btn.setEnabled(False)
        self.stop_record_btn.setEnabled(True)
        self.status_bar.showMessage(f"🔴 Recording: {filepath}")
    
    def stop_recording(self):
        """Stop video recording"""
        if not self.is_recording or not self.video_writer:
            return
        
        # Release video writer
        self.video_writer.release()
        self.video_writer = None
        self.is_recording = False
        
        # Calculate duration
        if self.recording_start_time:
            duration = (datetime.now() - self.recording_start_time).total_seconds()
            self.status_bar.showMessage(f"⏹️ Recording stopped ({duration:.1f}s)", 3000)
        
        # Update UI
        self.start_record_btn.setEnabled(True)
        self.stop_record_btn.setEnabled(False)
    
    def closeEvent(self, event):
        """Handle window close event"""
        # Stop recording if active
        if self.is_recording:
            self.stop_recording()
        
        self.disconnect_camera()
        event.accept()


def main():
    """Main entry point"""
    app = QApplication(sys.argv)
    
    # Set application style
    app.setStyle("Fusion")
    
    # Create and show window
    viewer = CameraViewer()
    viewer.show()
    
    sys.exit(app.exec_())


if __name__ == "__main__":
    main()
